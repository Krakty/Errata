/*
 * Copyright 2013, 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "VirtioPrivate.h"


// Largest indirect descriptor table; one table then fills one page.
static const uint16 kMaxIndirectSize = B_PAGE_SIZE / sizeof(struct vring_desc);


static inline uint32
round_to_pagesize(uint32 size)
{
	return (size + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
}


/*!	The used ring's index, which the device advances as it completes
	requests.
*/
static inline uint16
used_index(const struct vring& ring)
{
	return *(volatile uint16*)&ring.used->idx;
}


area_id
alloc_mem(void **virt, phys_addr_t *phy, size_t size, uint32 protection,
	const char *name)
{
	physical_entry pe;
	void * virtadr;
	area_id areaid;
	status_t rv;

	TRACE("allocating %ld bytes for %s\n", size, name);

	size = round_to_pagesize(size);
	areaid = create_area(name, &virtadr, B_ANY_KERNEL_ADDRESS, size,
		B_CONTIGUOUS, protection);
	if (areaid < B_OK) {
		ERROR("couldn't allocate area %s\n", name);
		return B_ERROR;
	}
	rv = get_memory_map(virtadr, size, &pe, 1);
	if (rv < B_OK) {
		delete_area(areaid);
		ERROR("couldn't get mapping for %s\n", name);
		return B_ERROR;
	}
	if (virt)
		*virt = virtadr;
	if (phy)
		*phy = pe.address;
	TRACE("area = %" B_PRId32 ", size = %ld, virt = %p, phy = %#" B_PRIxPHYSADDR "\n",
		areaid, size, virtadr, pe.address);
	return areaid;
}


//	#pragma mark -


VirtioQueue::VirtioQueue(VirtioDevice* device, uint16 queueNumber,
	uint16 ringSize, uint16 indirectMaxSize)
	:
	fDevice(device),
	fQueueNumber(queueNumber),
	fRingSize(ringSize),
	fRingFree(ringSize),
	fRingHeadIndex(0),
	fRingUsedIndex(0),
	fAvailableIndex(0),
	fNotifiedIndex(0),
	fEventIndex((device->Features() & VIRTIO_FEATURE_RING_EVENT_IDX) != 0),
	fDriverDisabledInterrupts(false),
	fInterruptsEnabled(true),
	fStatus(B_OK),
	fArea(-1),
	fIndirectMaxSize(0),
	fIndirectTableSize(0),
	fIndirectArea(-1),
	fIndirectTables(NULL),
	fIndirectPhysical(NULL),
	fCookies(NULL),
	fChainLength(NULL),
	fCallback(NULL),
	fCookie(NULL),
	fLock(B_SPINLOCK_INITIALIZER)
{
	fCookies = new(std::nothrow) void*[fRingSize];
	fChainLength = new(std::nothrow) uint16[fRingSize];
	if (fCookies == NULL || fChainLength == NULL) {
		fStatus = B_NO_MEMORY;
		return;
	}
	memset(fCookies, 0, sizeof(void*) * fRingSize);
	memset(fChainLength, 0, sizeof(uint16) * fRingSize);

	uint8* virtAddr;
	phys_addr_t physAddr;
	fAreaSize = vring_size(fRingSize, device->Alignment());
	fArea = alloc_mem((void **)&virtAddr, &physAddr, fAreaSize,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, "virtqueue");
	if (fArea < B_OK) {
		fStatus = fArea;
		return;
	}
	memset(virtAddr, 0, fAreaSize);
	vring_init(&fRing, fRingSize, virtAddr, device->Alignment());

	for (uint16 i = 0; i < fRingSize - 1; i++)
		fRing.desc[i].next = i + 1;
	fRing.desc[fRingSize - 1].next = UINT16_MAX;

	if ((fDevice->Features() & VIRTIO_FEATURE_RING_INDIRECT_DESC) != 0
		&& indirectMaxSize > 1) {
		fIndirectMaxSize = min_c(indirectMaxSize, kMaxIndirectSize);
		fStatus = _AllocateIndirectTables();
		if (fStatus != B_OK)
			return;
	}

	DisableInterrupt();

	status_t status = device->SetupQueue(fQueueNumber, fRingSize, physAddr,
		physAddr + ((addr_t)fRing.avail - (addr_t)fRing.desc),
		physAddr + ((addr_t)fRing.used - (addr_t)fRing.desc));
	if (status != B_OK)
		fStatus = status;
}


VirtioQueue::~VirtioQueue()
{
	if (fArea >= 0)
		delete_area(fArea);
	if (fIndirectArea >= 0)
		delete_area(fIndirectArea);
	delete[] fIndirectPhysical;
	delete[] fCookies;
	delete[] fChainLength;
}


/*!	Allocates one indirect descriptor table per ring descriptor. A table
	must be physically contiguous, but the tables need not be: they are
	packed into pages, none crossing a page boundary, so that the whole set
	needs no contiguous memory.
*/
status_t
VirtioQueue::_AllocateIndirectTables()
{
	size_t tableSize = sizeof(struct vring_desc);
	while (tableSize < fIndirectMaxSize * sizeof(struct vring_desc))
		tableSize <<= 1;
	fIndirectTableSize = tableSize;

	const uint32 tablesPerPage = B_PAGE_SIZE / tableSize;
	const uint32 pageCount = (fRingSize + tablesPerPage - 1) / tablesPerPage;

	void* address;
	fIndirectArea = create_area("virtqueue indirect", &address,
		B_ANY_KERNEL_ADDRESS, pageCount * B_PAGE_SIZE, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fIndirectArea < 0)
		return fIndirectArea;
	fIndirectTables = (uint8*)address;
	memset(fIndirectTables, 0, pageCount * B_PAGE_SIZE);

	fIndirectPhysical = new(std::nothrow) phys_addr_t[fRingSize];
	if (fIndirectPhysical == NULL)
		return B_NO_MEMORY;

	for (uint32 page = 0; page < pageCount; page++) {
		physical_entry entry;
		status_t status = get_memory_map(fIndirectTables + page * B_PAGE_SIZE,
			B_PAGE_SIZE, &entry, 1);
		if (status != B_OK)
			return status;

		for (uint32 i = 0; i < tablesPerPage; i++) {
			uint32 table = page * tablesPerPage + i;
			if (table >= fRingSize)
				break;
			fIndirectPhysical[table] = entry.address + i * tableSize;

			struct vring_desc* desc
				= (struct vring_desc*)(fIndirectTables + table * tableSize);
			for (uint16 j = 0; j < fIndirectMaxSize; j++)
				desc[j].next = j + 1;
		}
	}

	return B_OK;
}


status_t
VirtioQueue::SetupInterrupt(virtio_callback_func handler, void *cookie)
{
	fCallback = handler;
	fCookie = cookie;

	return B_OK;
}


/*!	Asks the device to signal used buffers, or not to. Must be called with
	fLock held.
	With VIRTIO_F_EVENT_IDX, the device signals when the used index passes
	used_event: to enable, set it to the next entry we have yet to see; to
	disable, set it just behind what we have seen, so that the device only
	passes it after a wrap-around of the index.
*/
void
VirtioQueue::_SetInterruptsEnabled(bool enabled)
{
	fInterruptsEnabled = enabled;

	if (fEventIndex) {
		volatile uint16* usedEvent = &vring_used_event(&fRing);
		*usedEvent = enabled ? fRingUsedIndex : (uint16)(fRingUsedIndex - 1);
		return;
	}

	if (enabled)
		fRing.avail->flags &= ~VRING_AVAIL_F_NO_INTERRUPT;
	else
		fRing.avail->flags |= VRING_AVAIL_F_NO_INTERRUPT;
}


void
VirtioQueue::DisableInterrupt()
{
	InterruptsSpinLocker locker(fLock);
	_SetInterruptsEnabled(false);
}


void
VirtioQueue::EnableInterrupt()
{
	InterruptsSpinLocker locker(fLock);
	if (!fDriverDisabledInterrupts)
		_SetInterruptsEnabled(true);
}


void
VirtioQueue::DriverDisableInterrupt()
{
	InterruptsSpinLocker locker(fLock);
	fDriverDisabledInterrupts = true;
	_SetInterruptsEnabled(false);
}


bool
VirtioQueue::DriverEnableInterrupt()
{
	InterruptsSpinLocker locker(fLock);
	fDriverDisabledInterrupts = false;
	_SetInterruptsEnabled(true);

	// The device writes the used index before it reads the interrupt
	// suppression fields, and we wrote those before reading the index:
	// either it sees interrupts enabled, or we see what it completed.
	memory_full_barrier();
	return used_index(fRing) != fRingUsedIndex;
}


/*!	Decides whether the device must be notified of the requests made
	available since the last notification. Must be called with fLock held.
*/
bool
VirtioQueue::_NeedsNotification()
{
	const uint16 newIndex = fAvailableIndex;
	const uint16 oldIndex = fNotifiedIndex;
	if (newIndex == oldIndex)
		return false;
	fNotifiedIndex = newIndex;

	// The available index must be visible to the device before we read
	// whether it wants to be notified; the device does the opposite.
	memory_full_barrier();

	if (fEventIndex) {
		const uint16 availEvent
			= *(volatile uint16*)&vring_avail_event(&fRing);
		return vring_need_event(availEvent, newIndex, oldIndex);
	}

	return (*(volatile uint16*)&fRing.used->flags & VRING_USED_F_NO_NOTIFY)
		== 0;
}


void
VirtioQueue::NotifyHost()
{
	InterruptsSpinLocker locker(fLock);
	bool notify = _NeedsNotification();
	locker.Unlock();

	if (notify)
		fDevice->NotifyQueue(fQueueNumber);
}


status_t
VirtioQueue::Interrupt()
{
	CALLED();

	while (true) {
		uint16 consumedBefore;
		uint16 completedBefore;
		{
			InterruptsSpinLocker locker(fLock);
			if (!fDriverDisabledInterrupts)
				_SetInterruptsEnabled(false);
			consumedBefore = fRingUsedIndex;
			completedBefore = used_index(fRing);
		}

		if (fCallback != NULL)
			fCallback(Device()->DriverCookie(), fCookie);

		InterruptsSpinLocker locker(fLock);
		if (fDriverDisabledInterrupts) {
			// The driver processes the completions itself, and enables
			// interrupts again when it is done.
			return B_OK;
		}
		_SetInterruptsEnabled(true);

		// The device raises no interrupt for a request it completes while
		// interrupts are disabled, nor, with VIRTIO_F_EVENT_IDX, for one
		// completed before used_event was moved up to what the callback
		// consumed. So look at the used ring again: the device writes the
		// used index before it reads the suppression fields, and the above
		// wrote those before this reads the index. Either the device sees
		// interrupts enabled and raises one, or this sees what is left and
		// runs the callback again, which then also moves used_event on.
		//
		// Drivers that only wake a thread from the callback, and dequeue
		// there (like the balloon), leave what they were called for in the
		// ring: do not spin on that in interrupt context. Run the callback
		// again only if it consumed something, or if the device completed
		// more while it ran.
		memory_full_barrier();
		const uint16 completed = used_index(fRing);
		if (fCallback == NULL || completed == fRingUsedIndex
			|| (fRingUsedIndex == consumedBefore
				&& completed == completedBefore))
			return B_OK;
	}
}


bool
VirtioQueue::Dequeue(void** _cookie, uint32* _usedLength)
{
	TRACE("Dequeue() fRingUsedIndex: %u\n", fRingUsedIndex);
	InterruptsSpinLocker locker(fLock);

	if (fRingUsedIndex == used_index(fRing))
		return false;

	// read the entry only after seeing the index
	memory_read_barrier();
	uint16 usedIndex = fRingUsedIndex++ & (fRingSize - 1);
	TRACE("Dequeue() usedIndex: %u\n", usedIndex);
	struct vring_used_elem *element = &fRing.used->ring[usedIndex];
	uint16 descriptorIndex = element->id;
	if (descriptorIndex >= fRingSize) {
		panic("VirtioQueue::Dequeue() queue %u: device returned descriptor "
			"%u, ring size %u\n", fQueueNumber, descriptorIndex, fRingSize);
		return false;
	}
	if (_usedLength != NULL)
		*_usedLength = element->len;

	if (_cookie != NULL)
		*_cookie = fCookies[descriptorIndex];

	uint16 size = fChainLength[descriptorIndex];
	if (size == 0)
		panic("VirtioQueue::Dequeue() size is zero\n");
	fCookies[descriptorIndex] = NULL;
	fChainLength[descriptorIndex] = 0;
	fRingFree += size;
	size--;

	uint16 index = descriptorIndex;
	if ((fRing.desc[index].flags & VRING_DESC_F_INDIRECT) == 0) {
		while ((fRing.desc[index].flags & VRING_DESC_F_NEXT) != 0) {
			index = fRing.desc[index].next;
			size--;
		}
	}

	if (size > 0)
		panic("VirtioQueue::Dequeue() descriptors left %d\n", size);

	fRing.desc[index].next = fRingHeadIndex;
	fRingHeadIndex = descriptorIndex;
	TRACE("Dequeue() fRingHeadIndex: %u\n", fRingHeadIndex);

	if (fEventIndex && fInterruptsEnabled) {
		// The device only interrupts when its used index passes used_event:
		// keep it at what has been consumed, or the device would stay
		// silent once a driver dequeues outside of the interrupt handler.
		*(volatile uint16*)&vring_used_event(&fRing) = fRingUsedIndex;
	}

	return true;
}


status_t
VirtioQueue::QueueRequest(const physical_entry* vector, size_t readVectorCount,
	size_t writtenVectorCount, void *cookie, uint32 flags)
{
	CALLED();

	const size_t count = readVectorCount + writtenVectorCount;
	if (count < 1)
		return B_BAD_VALUE;

	// One indirect table takes a single ring descriptor, so it pays as soon
	// as a request has more than one buffer. A request too large for a
	// table can still use a direct chain.
	const bool indirect = fIndirectMaxSize > 0 && count > 1
		&& count <= fIndirectMaxSize;
	if (!indirect && count > fRingSize)
		return B_BAD_VALUE;
	const size_t needed = indirect ? 1 : count;

	InterruptsSpinLocker locker(fLock);

	if (needed > fRingFree)
		return B_BUSY;

	const uint16 head = fRingHeadIndex;
	if (indirect) {
		struct vring_desc* table
			= (struct vring_desc*)(fIndirectTables + head * fIndirectTableSize);
		_QueueVector(0, table, vector, readVectorCount, writtenVectorCount);

		fRing.desc[head].addr = fIndirectPhysical[head];
		fRing.desc[head].len = count * sizeof(struct vring_desc);
		fRing.desc[head].flags = VRING_DESC_F_INDIRECT;
		fRingHeadIndex = fRing.desc[head].next;
	} else {
		fRingHeadIndex = _QueueVector(head, fRing.desc, vector,
			readVectorCount, writtenVectorCount);
	}
	fRingFree -= needed;
	fChainLength[head] = needed;
	fCookies[head] = cookie;

	// make the request available
	fRing.avail->ring[fAvailableIndex & (fRingSize - 1)] = head;
	memory_write_barrier();
	fAvailableIndex++;
	*(volatile uint16*)&fRing.avail->idx = fAvailableIndex;

	bool notify = (flags & VIRTIO_QUEUE_REQUEST_NO_NOTIFY) == 0
		&& _NeedsNotification();
	locker.Unlock();

	if (notify)
		fDevice->NotifyQueue(fQueueNumber);

	return B_OK;
}


/*!	Writes the vector into the descriptor chain starting at \a insertIndex,
	following the descriptors' next links. Returns the index following the
	last descriptor used.
*/
uint16
VirtioQueue::_QueueVector(uint16 insertIndex, struct vring_desc *desc,
	const physical_entry* vector, size_t readVectorCount,
	size_t writtenVectorCount)
{
	CALLED();
	uint16 index = insertIndex;
	size_t total = readVectorCount + writtenVectorCount;
	for (size_t i = 0; i < total; i++, index = desc[index].next) {
		desc[index].addr = vector[i].address;
		desc[index].len =  vector[i].size;
		desc[index].flags = 0;
		if (i < total - 1)
			desc[index].flags |= VRING_DESC_F_NEXT;
		if (i >= readVectorCount)
			desc[index].flags |= VRING_DESC_F_WRITE;
	}

	return index;
}

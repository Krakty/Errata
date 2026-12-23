/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <condition_variable.h>
#include <kernel.h>
#include <lock.h>
#include <smp.h>
#include <thread.h>
#include <AutoDeleter.h>
#include <StackOrHeapArray.h>
#include <fs/devfs.h>
#include <util/AutoLock.h>
#include <util/OpenHashTable.h>
#include <virtio.h>
#include <AutoDeleterDrivers.h>
#include <virtio_memory_map.h>

#include "dma_resources.h"
#include "IORequest.h"
#include "IOScheduler.h"

#include "virtio_blk.h"


static const uint8 kDriveIcon[] = {
	0x6e, 0x63, 0x69, 0x66, 0x08, 0x03, 0x01, 0x00, 0x00, 0x02, 0x00, 0x16,
	0x02, 0x3c, 0xc7, 0xee, 0x38, 0x9b, 0xc0, 0xba, 0x16, 0x57, 0x3e, 0x39,
	0xb0, 0x49, 0x77, 0xc8, 0x42, 0xad, 0xc7, 0x00, 0xff, 0xff, 0xd3, 0x02,
	0x00, 0x06, 0x02, 0x3c, 0x96, 0x32, 0x3a, 0x4d, 0x3f, 0xba, 0xfc, 0x01,
	0x3d, 0x5a, 0x97, 0x4b, 0x57, 0xa5, 0x49, 0x84, 0x4d, 0x00, 0x47, 0x47,
	0x47, 0xff, 0xa5, 0xa0, 0xa0, 0x02, 0x00, 0x16, 0x02, 0xbc, 0x59, 0x2f,
	0xbb, 0x29, 0xa7, 0x3c, 0x0c, 0xe4, 0xbd, 0x0b, 0x7c, 0x48, 0x92, 0xc0,
	0x4b, 0x79, 0x66, 0x00, 0x7d, 0xff, 0xd4, 0x02, 0x00, 0x06, 0x02, 0x38,
	0xdb, 0xb4, 0x39, 0x97, 0x33, 0xbc, 0x4a, 0x33, 0x3b, 0xa5, 0x42, 0x48,
	0x6e, 0x66, 0x49, 0xee, 0x7b, 0x00, 0x59, 0x67, 0x56, 0xff, 0xeb, 0xb2,
	0xb2, 0x03, 0xa7, 0xff, 0x00, 0x03, 0xff, 0x00, 0x00, 0x04, 0x01, 0x80,
	0x07, 0x0a, 0x06, 0x22, 0x3c, 0x22, 0x49, 0x44, 0x5b, 0x5a, 0x3e, 0x5a,
	0x31, 0x39, 0x25, 0x0a, 0x04, 0x22, 0x3c, 0x44, 0x4b, 0x5a, 0x31, 0x39,
	0x25, 0x0a, 0x04, 0x44, 0x4b, 0x44, 0x5b, 0x5a, 0x3e, 0x5a, 0x31, 0x0a,
	0x04, 0x22, 0x3c, 0x22, 0x49, 0x44, 0x5b, 0x44, 0x4b, 0x08, 0x02, 0x27,
	0x43, 0xb8, 0x14, 0xc1, 0xf1, 0x08, 0x02, 0x26, 0x43, 0x29, 0x44, 0x0a,
	0x05, 0x44, 0x5d, 0x49, 0x5d, 0x60, 0x3e, 0x5a, 0x3b, 0x5b, 0x3f, 0x08,
	0x0a, 0x07, 0x01, 0x06, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x10, 0x01, 0x17,
	0x84, 0x00, 0x04, 0x0a, 0x01, 0x01, 0x01, 0x00, 0x0a, 0x02, 0x01, 0x02,
	0x00, 0x0a, 0x03, 0x01, 0x03, 0x00, 0x0a, 0x04, 0x01, 0x04, 0x10, 0x01,
	0x17, 0x85, 0x20, 0x04, 0x0a, 0x06, 0x01, 0x05, 0x30, 0x24, 0xb3, 0x99,
	0x01, 0x17, 0x82, 0x00, 0x04, 0x0a, 0x05, 0x01, 0x05, 0x30, 0x20, 0xb2,
	0xe6, 0x01, 0x17, 0x82, 0x00, 0x04
};


#define VIRTIO_BLOCK_DRIVER_MODULE_NAME "drivers/disk/virtual/virtio_block/driver_v1"
#define VIRTIO_BLOCK_DEVICE_MODULE_NAME "drivers/disk/virtual/virtio_block/device_v1"
#define VIRTIO_BLOCK_DEVICE_ID_GENERATOR	"virtio_block/device_id"

// virtio-blk addresses the disk in 512-byte sectors, whatever its block size
#define VIRTIO_SECTOR_SIZE			512

#define MAX_QUEUES					64
	// request queues used at most (one per CPU)
#define MAX_TRANSFER_SIZE			(4 * 1024 * 1024)
	// largest data transfer of a single virtio request
#define MAX_TRIM_SEGMENTS			(B_PAGE_SIZE \
										/ sizeof(virtio_blk_discard_write_zeroes))
#define REQUEST_WAIT_WARNING		(30 * 1000 * 1000)
#define BOUNCE_BUFFER_COUNT			16


//#define TRACE_VIRTIO_BLOCK
#ifdef TRACE_VIRTIO_BLOCK
#	define TRACE(x...) dprintf("virtio_block: " x)
#else
#	define TRACE(x...) ;
#endif
#define TRACE_ALWAYS(x...)	dprintf("virtio_block: " x)
#define ERROR(x...)			dprintf("\33[33mvirtio_block:\33[0m " x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


struct virtio_block_driver_info;
struct request_queue;


// Small requests from virtual memory go through buffers of the driver:
// copying a few KB costs less than locking the caller's memory, which
// serializes all threads of a team on its address space.
static const size_t kSmallRequestSize = 16 * 1024;
static const uint16 kSmallBufferCount = 32;


/*!	Tracks the virtio requests one I/O operation was split into. It lives on
	the stack of the thread that waits for it.
*/
struct block_request {
	block_request()
		:
		lock(B_SPINLOCK_INITIALIZER),
		pending(0),
		status(B_OK)
	{
		condition.Init(this, "virtio block request");
	}

	spinlock			lock;
		// protects pending and status against the interrupt handler
	int32				pending;
	status_t			status;
	ConditionVariable	condition;
		// notified when pending drops to zero
};


/*!	The device-visible header and status byte of one virtio request. */
struct request_slot {
	virtio_blk_outhdr*	header;
	phys_addr_t			headerPhysical;
	uint8*				status;
	phys_addr_t			statusPhysical;
	block_request*		request;
	request_queue*		queue;
	uint16				index;
};


struct request_queue {
	virtio_block_driver_info* info;
	::virtio_queue		queue;
	uint16				index;

	spinlock			lock;
		// protects the free slots
	ConditionVariable	completion;
		// notified whenever requests of this queue complete

	area_id				slotArea;
	request_slot*		slots;

	// buffers for small requests (kSmallRequestSize), protected by lock
	area_id				smallArea;
	uint8*				smallBuffers;
	phys_addr_t			smallPhysical;
	uint16				smallFree[kSmallBufferCount];
	uint16				smallFreeCount;
	uint16*				freeSlots;
	uint16				freeCount;
	uint16				slotCount;
};


struct BlockRequestOwner : IORequestOwner {
	IORequestList		requests_queue;
	BlockRequestOwner*	hash_link;

	void Dump() const {}
};


struct RequestOwnerHashDefinition {
	typedef thread_id KeyType;
	typedef BlockRequestOwner ValueType;

	size_t HashKey(thread_id key) const			{ return key; }
	size_t Hash(const ValueType* value) const	{ return value->thread; }
	bool Compare(thread_id key, const ValueType* value) const
		{ return value->thread == key; }
	ValueType*& GetLink(ValueType* value) const
		{ return value->hash_link; }
};

typedef BOpenHashTable<RequestOwnerHashDefinition, false> RequestOwnerHashTable;


struct virtio_block_driver_info {
	device_node*			node;
	::virtio_device			virtio_device;
	virtio_device_interface*	virtio;

	struct virtio_blk_config	config;

	uint64 					features;
	uint64					capacity;
	uint32					block_size;
	uint32					physical_block_size;
	status_t				media_status;

	request_queue*			queues;
	uint32					queue_count;

	uint32					max_segments;
		// data segments per virtio request
	uint32					max_segment_size;
	uint32					max_transfer_size;

	DMAResource*			dma_resource;
	sem_id					dma_buffers_sem;
	rw_lock					rounded_write_lock;
		// writes that are not block aligned read, modify, and write whole
		// blocks; they must not interleave with other writes to the same
		// blocks

	RequestOwnerHashTable*	request_owners;
	spinlock				request_owners_lock;
		// the table does not grow: short, allocation-free sections

	mutex					trim_lock;
	area_id					trim_area;
	virtio_blk_discard_write_zeroes* trim_segments;
	phys_addr_t				trim_segments_physical;

	int32					id;
	char					name[64];
		// published device path
	int32					removed;
		// the device was unplugged: it takes no new requests
};


typedef struct {
	virtio_block_driver_info*		info;
} virtio_block_handle;


static device_manager_info* sDeviceManager;


status_t virtio_block_set_capacity(virtio_block_driver_info* info,
	bool* _changed);


const char *
get_feature_name(uint64 feature)
{
	switch (feature) {
		case VIRTIO_BLK_F_BARRIER:
			return "host barrier";
		case VIRTIO_BLK_F_SIZE_MAX:
			return "maximum segment size";
		case VIRTIO_BLK_F_SEG_MAX:
			return "maximum segment count";
		case VIRTIO_BLK_F_GEOMETRY:
			return "disk geometry";
		case VIRTIO_BLK_F_RO:
			return "read only";
		case VIRTIO_BLK_F_BLK_SIZE:
			return "block size";
		case VIRTIO_BLK_F_SCSI:
			return "scsi commands";
		case VIRTIO_BLK_F_FLUSH:
			return "flush command";
		case VIRTIO_BLK_F_TOPOLOGY:
			return "topology";
		case VIRTIO_BLK_F_CONFIG_WCE:
			return "config wce";
		case VIRTIO_BLK_F_MQ:
			return "multiqueue";
		case VIRTIO_BLK_F_DISCARD:
			return "discard";
		case VIRTIO_BLK_F_WRITE_ZEROES:
			return "write zeroes";
	}
	return NULL;
}


static status_t
get_geometry(virtio_block_handle* handle, device_geometry* geometry)
{
	virtio_block_driver_info* info = handle->info;

	devfs_compute_geometry_size(geometry, info->capacity, info->block_size);
	geometry->bytes_per_physical_sector = info->physical_block_size;

	geometry->device_type = B_DISK;
	geometry->removable = false;

	geometry->read_only = ((info->features & VIRTIO_BLK_F_RO) != 0);
	geometry->write_once = false;

	TRACE("virtio_block: get_geometry(): %" B_PRIu32 ", %" B_PRIu32 ", %" B_PRIu32 ", %" B_PRIu32
		", %d, %d, %d, %d\n", geometry->bytes_per_sector, geometry->sectors_per_track,
		geometry->cylinder_count, geometry->head_count, geometry->device_type,
		geometry->removable, geometry->read_only, geometry->write_once);

	return B_OK;
}


static void
virtio_block_config_callback(void* driverCookie)
{
	virtio_block_driver_info* info = (virtio_block_driver_info*)driverCookie;

	status_t status = info->virtio->read_device_config(info->virtio_device, 0,
		&info->config, sizeof(struct virtio_blk_config));
	if (status != B_OK)
		return;

	bool changed = false;
	if (virtio_block_set_capacity(info, &changed) == B_OK && changed)
		info->media_status = B_DEV_MEDIA_CHANGED;
}


//	#pragma mark - request queues


/*!	Interrupt handler of a request queue: completes the finished requests. */
static void
virtio_block_callback(void* driverCookie, void* cookie)
{
	request_queue* queue = (request_queue*)cookie;
	virtio_block_driver_info* info = queue->info;

	bool completed = false;
	void* slotCookie;
	while (info->virtio->queue_dequeue(queue->queue, &slotCookie, NULL)) {
		request_slot* slot = (request_slot*)slotCookie;
		block_request* request = slot->request;
		slot->request = NULL;

		status_t status;
		switch (*slot->status) {
			case VIRTIO_BLK_S_OK:
				status = B_OK;
				break;
			case VIRTIO_BLK_S_UNSUPP:
				status = B_NOT_SUPPORTED;
				break;
			default:
				status = B_IO_ERROR;
				break;
		}

		{
			SpinLocker locker(queue->lock);
			queue->freeSlots[queue->freeCount++] = slot->index;
		}

		{
			// The waiter only returns after it got the lock with nothing
			// pending: releasing it is the last access to the request.
			SpinLocker locker(request->lock);
			if (status != B_OK && request->status == B_OK)
				request->status = status;
			if (--request->pending == 0)
				request->condition.NotifyAll();
		}
		completed = true;
	}

	if (completed)
		queue->completion.NotifyAll();
}


static request_queue*
get_queue(virtio_block_driver_info* info)
{
	return &info->queues[smp_get_current_cpu() % info->queue_count];
}


/*!	Waits until all virtio requests of \a request have completed. Requests
	cannot be taken back from the device, so this does not give up; it only
	complains if the device takes very long.
*/
static void
wait_for_request(request_queue* queue, block_request* request)
{
	while (true) {
		ConditionVariableEntry entry;
		{
			InterruptsSpinLocker locker(request->lock);
			if (request->pending == 0)
				return;
			request->condition.Add(&entry);
		}

		if (entry.Wait(B_RELATIVE_TIMEOUT, REQUEST_WAIT_WARNING)
				== B_TIMED_OUT) {
			ERROR("queue %u: request still pending after %d s\n",
				queue->index, REQUEST_WAIT_WARNING / 1000000);
		}
	}
}


/*!	Takes a free request slot of \a queue, waiting for one if necessary.
	Requests queued without notification are announced to the device before
	waiting, as their completion is what frees a slot.
*/
static request_slot*
acquire_slot(request_queue* queue)
{
	virtio_block_driver_info* info = queue->info;

	while (true) {
		ConditionVariableEntry entry;
		{
			InterruptsSpinLocker locker(queue->lock);
			if (queue->freeCount > 0)
				return &queue->slots[queue->freeSlots[--queue->freeCount]];
			queue->completion.Add(&entry);
		}

		info->virtio->queue_notify(queue->queue);
		entry.Wait(B_RELATIVE_TIMEOUT, REQUEST_WAIT_WARNING);
	}
}


/*!	Queues one virtio request: header, data vectors, and status byte. The
	device is not notified unless \a notify is true.
	\a entries has \a vecCount + 2 elements: the data vectors are
	entries[1] to entries[vecCount], the first and the last element are set
	here to the header and the status byte. The caller provides the room for
	them, so that the vectors need no copy on this stack: the file systems,
	the VM and interrupts are stacked below and on top of it.
*/
static status_t
submit_request(request_queue* queue, block_request* request, uint32 type,
	uint64 sector, physical_entry* entries, uint32 vecCount,
	bool deviceReads, bool notify)
{
	virtio_block_driver_info* info = queue->info;

	request_slot* slot = acquire_slot(queue);

	slot->header->type = type;
	slot->header->ioprio = 0;
	slot->header->sector = sector;
	*slot->status = 0xff;
	slot->request = request;

	entries[0].address = slot->headerPhysical;
	entries[0].size = sizeof(virtio_blk_outhdr);
	entries[vecCount + 1].address = slot->statusPhysical;
	entries[vecCount + 1].size = sizeof(uint8);

	const size_t readCount = 1 + (deviceReads ? vecCount : 0);
	const size_t writtenCount = 1 + (deviceReads ? 0 : vecCount);

	{
		InterruptsSpinLocker locker(request->lock);
		request->pending++;
	}

	while (true) {
		status_t status = info->virtio->queue_request_etc(queue->queue,
			entries, readCount, writtenCount, slot,
			notify ? 0 : VIRTIO_QUEUE_REQUEST_NO_NOTIFY);
		if (status == B_OK)
			return B_OK;

		if (status != B_BUSY) {
			// not queued: undo
			slot->request = NULL;
			{
				InterruptsSpinLocker locker(queue->lock);
				queue->freeSlots[queue->freeCount++] = slot->index;
			}
			InterruptsSpinLocker locker(request->lock);
			request->pending--;
			return status;
		}

		// The ring is full (only possible without indirect descriptors);
		// wait for completions to make room.
		ConditionVariableEntry entry;
		queue->completion.Add(&entry);
		if (info->virtio->queue_free_count(queue->queue) >= vecCount + 2)
			continue;
		info->virtio->queue_notify(queue->queue);
		entry.Wait(B_RELATIVE_TIMEOUT, REQUEST_WAIT_WARNING);
	}
}


/*!	Transfers between the device and the physical vectors \a vecs, starting
	at byte \a offset. The total length must be a multiple of the block
	size. The transfer is split into as few virtio requests as the device
	limits allow; all of them are in flight at the same time.
*/
static status_t
do_physical_io(virtio_block_driver_info* info, bool write, off_t offset,
	const physical_entry* vecs, uint32 vecCount)
{
	request_queue* queue = get_queue(info);
	block_request request;

	// A chunk has at most a segment per vec, plus one per split of a vec
	// larger than the segment size. Sized to that, small requests do not
	// allocate. The array has room for the header in front of the chunk and
	// the status byte behind it (see submit_request()).
	phys_size_t totalLength = 0;
	for (uint32 i = 0; i < vecCount; i++)
		totalLength += vecs[i].size;
	const size_t chunkSize = std::min((phys_size_t)info->max_segments,
		vecCount + totalLength / info->max_segment_size + 1);
	BStackOrHeapArray<physical_entry, 18> entries(chunkSize + 2);
	if (!entries.IsValid())
		return B_NO_MEMORY;
	physical_entry* chunk = &entries[1];

	const uint32 blockSize = info->block_size;
	const uint32 type = write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;

	// cursor into vecs
	uint32 vecIndex = 0;
	phys_size_t vecOffset = 0;
	status_t status = B_OK;

	while (vecIndex < vecCount) {
		uint32 count = 0;
		phys_size_t length = 0;

		// fill a chunk
		while (vecIndex < vecCount && count < chunkSize
			&& length < info->max_transfer_size) {
			phys_size_t size = vecs[vecIndex].size - vecOffset;
			size = std::min(size, (phys_size_t)info->max_segment_size);
			size = std::min(size,
				(phys_size_t)(info->max_transfer_size - length));

			chunk[count].address = vecs[vecIndex].address + vecOffset;
			chunk[count].size = size;
			count++;
			length += size;

			vecOffset += size;
			if (vecOffset == vecs[vecIndex].size) {
				vecIndex++;
				vecOffset = 0;
			}
		}

		// A request must cover whole blocks: give back the bytes past the
		// last full block to the next chunk.
		phys_size_t excess = length % blockSize;
		if (excess != 0 && vecIndex < vecCount) {
			length -= excess;
			while (excess > 0) {
				physical_entry& last = chunk[count - 1];
				phys_size_t back = std::min(excess, (phys_size_t)last.size);
				last.size -= back;
				excess -= back;
				if (last.size == 0)
					count--;

				// move the cursor back
				if (vecOffset == 0) {
					vecIndex--;
					vecOffset = vecs[vecIndex].size;
				}
				vecOffset -= back;
			}
		}

		if (count == 0 || length == 0) {
			// cannot happen with a block size multiple in total
			status = B_BAD_VALUE;
			break;
		}

		const bool last = vecIndex >= vecCount;
		status = submit_request(queue, &request, type,
			offset / VIRTIO_SECTOR_SIZE, entries, count, write, last);
		if (status != B_OK)
			break;

		offset += length;
	}

	if (status != B_OK)
		info->virtio->queue_notify(queue->queue);

	wait_for_request(queue, &request);

	if (status == B_OK)
		status = request.status;
	return status;
}


/*!	Does a request with at most one data vector, which the device reads. */
static status_t
do_simple_request(virtio_block_driver_info* info, uint32 type, uint64 sector,
	const physical_entry* vec)
{
	request_queue* queue = get_queue(info);
	block_request request;

	physical_entry entries[3];
	const uint32 vecCount = vec != NULL ? 1 : 0;
	if (vec != NULL)
		entries[1] = *vec;

	status_t status = submit_request(queue, &request, type, sector, entries,
		vecCount, true, true);
	wait_for_request(queue, &request);

	return status == B_OK ? request.status : status;
}


//	#pragma mark - I/O requests


static status_t
do_bounced_io(virtio_block_driver_info* info, io_request* request)
{
	CALLED();

	WriteLocker writeLocker;
	if (request->IsWrite())
		writeLocker.SetTo(info->rounded_write_lock, false);

	status_t status = acquire_sem(info->dma_buffers_sem);
	if (status != B_OK) {
		request->SetStatusAndNotify(status);
		return status;
	}

	while (request->RemainingBytes() > 0) {
		IOOperation operation;
		status = info->dma_resource->TranslateNext(request, &operation, 0);
		if (status != B_OK)
			break;

		do {
			TRACE("%p: IOO offset: %" B_PRIdOFF ", length: %" B_PRIuGENADDR
				", write: %s\n", request, operation.Offset(),
				operation.Length(), operation.IsWrite() ? "yes" : "no");

			status = do_physical_io(info, operation.IsWrite(),
				operation.Offset(), (const physical_entry*)operation.Vecs(),
				operation.VecCount());

			operation.SetStatus(status,
				status == B_OK ? operation.Length() : 0);
		} while (status == B_OK && !operation.Finish());

		if (status == B_OK && operation.Status() != B_OK)
			status = operation.Status();

		request->OperationFinished(&operation);
		info->dma_resource->RecycleBuffer(operation.Buffer());

		if (status != B_OK)
			break;

		// OperationFinished() has set the status: reset it, or a failure of
		// the next operation would not be reported, and the request never
		// be notified.
		if (request->RemainingBytes() > 0)
			request->SetUnfinished();
	}

	release_sem(info->dma_buffers_sem);

	// Notify() also takes care of UnlockMemory().
	if (!request->IsFinished())
		request->SetStatusAndNotify(status);
	else
		request->NotifyFinished();
	return status;
}


/*!	Runs a small block-aligned request through a buffer of the driver.
	Returns B_BUSY without doing anything if none is free.
*/
static status_t
do_small_io(virtio_block_driver_info* info, io_request* request)
{
	request_queue* queue = get_queue(info);
	uint16 index;
	{
		InterruptsSpinLocker locker(queue->lock);
		if (queue->smallFreeCount == 0)
			return B_BUSY;
		index = queue->smallFree[--queue->smallFreeCount];
	}

	uint8* data = queue->smallBuffers + index * kSmallRequestSize;
	physical_entry entry;
	entry.address = queue->smallPhysical + index * kSmallRequestSize;
	entry.size = request->Length();

	status_t status = B_OK;
	if (request->IsWrite())
		status = request->CopyData(request->Offset(), data, entry.size);

	if (status == B_OK) {
		ReadLocker readLocker;
		if (request->IsWrite())
			readLocker.SetTo(info->rounded_write_lock, false);

		status = do_physical_io(info, request->IsWrite(), request->Offset(),
			&entry, 1);
	}

	if (status == B_OK && !request->IsWrite())
		status = request->CopyData(data, request->Offset(), entry.size);

	{
		InterruptsSpinLocker locker(queue->lock);
		queue->smallFree[queue->smallFreeCount++] = index;
	}

	request->SetTransferredBytes(status != B_OK,
		status == B_OK ? request->Length() : 0);
	request->SetStatusAndNotify(status);
	// B_BUSY would mean nothing was done
	return status == B_BUSY ? B_ERROR : status;
}


/*!	Carries out \a request and notifies it, whatever the outcome: as its
	owner may delete it as soon as it is notified, neither this function nor
	its caller may touch the request afterwards.
*/
static status_t
do_io(virtio_block_driver_info* info, io_request* request)
{
	CALLED();

	const off_t deviceSize = info->capacity * info->block_size;
	if (request->Offset() < 0
		|| request->Offset() + (off_t)request->Length() > deviceSize) {
		request->SetStatusAndNotify(ERANGE);
		return ERANGE;
	}
	if (request->IsWrite() && (info->features & VIRTIO_BLK_F_RO) != 0) {
		request->SetStatusAndNotify(B_READ_ONLY_DEVICE);
		return B_READ_ONLY_DEVICE;
	}

	IOBuffer* buffer = request->Buffer();
	const uint32 blockSize = info->block_size;
	if (request->Length() == 0) {
		request->SetTransferredBytes(false, 0);
		request->SetStatusAndNotify(B_OK);
		return B_OK;
	}

	// (copying from another team's memory needs it locked, though)
	if (!buffer->IsPhysical() && request->Length() <= kSmallRequestSize
		&& (!buffer->IsUser()
			|| request->TeamID() == team_get_current_team_id())
		&& (request->Offset() % blockSize) == 0
		&& (request->Length() % blockSize) == 0) {
		status_t status = do_small_io(info, request);
		if (status != B_BUSY)
			return status;
		// no buffer free: lock the memory instead
	}

	if (!buffer->IsPhysical()) {
		// The DMA resource needs it locked, too.
		status_t status = buffer->LockMemory(request->TeamID(),
			request->IsWrite());
		if (status != B_OK) {
			ERROR("failed to lock memory: %s\n", strerror(status));
			request->SetStatusAndNotify(status);
			return status;
		}
		// SetStatusAndNotify() takes care of unlocking memory.
	}

	if ((request->Offset() % blockSize) != 0
		|| (request->Length() % blockSize) != 0) {
		// partial blocks: read, modify, write whole blocks
		return do_bounced_io(info, request);
	}

	physical_entry* vecs = NULL;
	uint32 vecCount = 0;
	const uint32 maxVecs = buffer->IsPhysical() ? 0
		: request->Length() / B_PAGE_SIZE + 2 * buffer->VecCount();
	BStackOrHeapArray<physical_entry, 34> virtualVecs(maxVecs);

	if (buffer->IsPhysical()) {
		vecs = (physical_entry*)buffer->Vecs();
		vecCount = buffer->VecCount();
	} else {
		if (!virtualVecs.IsValid()) {
			request->SetStatusAndNotify(B_NO_MEMORY);
			return B_NO_MEMORY;
		}
		vecs = virtualVecs;

		// The memory is locked: look it up without the translation map lock,
		// on which many threads doing I/O would queue up otherwise.
		VMAddressSpace* addressSpace = buffer->IsUser()
			? VMAddressSpace::Get(request->TeamID())
			: VMAddressSpace::GetKernel();
		if (addressSpace == NULL) {
			request->SetStatusAndNotify(B_BAD_TEAM_ID);
			return B_BAD_TEAM_ID;
		}
		VMAddressSpacePutter addressSpacePutter(addressSpace);

		for (size_t i = 0; i < buffer->VecCount(); i++) {
			generic_io_vec virt = buffer->VecAt(i);
			uint32 entries = maxVecs - vecCount;
			status_t status = virtio_get_wired_memory_map(addressSpace,
				(void*)virt.base, virt.length, vecs + vecCount, &entries);
			if (status != B_OK) {
				ERROR("get_memory_map failed: %s\n", strerror(status));
				request->SetStatusAndNotify(status);
				return status;
			}
			vecCount += entries;
		}
	}

	ReadLocker readLocker;
	if (request->IsWrite())
		readLocker.SetTo(info->rounded_write_lock, false);

	status_t status = do_physical_io(info, request->IsWrite(),
		request->Offset(), vecs, vecCount);

	readLocker.Unlock();

	request->SetTransferredBytes(status != B_OK,
		status == B_OK ? request->Length() : 0);
	request->SetStatusAndNotify(status);
	return status;
}


static status_t
virtio_block_flush(virtio_block_driver_info* info)
{
	if ((info->features & VIRTIO_BLK_F_FLUSH) == 0)
		return B_OK;

	return do_simple_request(info, VIRTIO_BLK_T_FLUSH, 0, NULL);
}


static status_t
virtio_block_trim(virtio_block_driver_info* info, fs_trim_data* trimData)
{
	uint32 type;
	uint32 flags = 0;
	uint64 maxSectors;
	uint32 maxSegments;
	if ((info->features & VIRTIO_BLK_F_DISCARD) != 0) {
		type = VIRTIO_BLK_T_DISCARD;
		maxSectors = info->config.max_discard_sectors;
		maxSegments = info->config.max_discard_seg;
	} else if ((info->features & VIRTIO_BLK_F_WRITE_ZEROES) != 0) {
		// Zeroing does what trimming promises, and lets the device free the
		// blocks.
		type = VIRTIO_BLK_T_WRITE_ZEROES;
		flags = VIRTIO_BLK_WRITE_ZEROES_FLAG_UNMAP;
		maxSectors = info->config.max_write_zeroes_sectors;
		maxSegments = info->config.max_write_zeroes_seg;
	} else
		return B_NOT_SUPPORTED;

	if (maxSectors == 0)
		maxSectors = UINT32_MAX;
	maxSectors = std::min(maxSectors, (uint64)UINT32_MAX);
	// whole blocks only
	maxSectors -= maxSectors % (info->block_size / VIRTIO_SECTOR_SIZE);
	if (maxSectors == 0) {
		// the device cannot take a single block at once
		return B_NOT_SUPPORTED;
	}
	if (maxSegments == 0)
		maxSegments = 1;
	maxSegments = std::min(maxSegments, (uint32)MAX_TRIM_SEGMENTS);

	trimData->trimmed_size = 0;

	const uint64 deviceSize = info->capacity * info->block_size;
	const uint32 blockSize = info->block_size;

	MutexLocker locker(info->trim_lock);

	uint32 segmentCount = 0;
	uint64 segmentBytes = 0;
	status_t status = B_OK;

	for (uint32 i = 0; i <= trimData->range_count; i++) {
		uint64 offset = 0;
		uint64 length = 0;
		if (i < trimData->range_count) {
			offset = trimData->ranges[i].offset;
			length = trimData->ranges[i].size;
			if (offset >= deviceSize)
				return B_BAD_VALUE;
			length = std::min(length, deviceSize - offset);

			// whole blocks only; some space at either end may stay
			uint64 start = ROUNDUP(offset, blockSize);
			if (start - offset >= length)
				length = 0;
			else
				length = ROUNDDOWN(length - (start - offset), blockSize);
			offset = start;
		}

		while (length > 0 || (i == trimData->range_count && segmentCount > 0)) {
			if (length > 0 && segmentCount < maxSegments) {
				uint64 sectors = std::min(length / VIRTIO_SECTOR_SIZE,
					maxSectors);
				virtio_blk_discard_write_zeroes& segment
					= info->trim_segments[segmentCount++];
				segment.sector = offset / VIRTIO_SECTOR_SIZE;
				segment.num_sectors = sectors;
				segment.flags = flags;
				offset += sectors * VIRTIO_SECTOR_SIZE;
				length -= sectors * VIRTIO_SECTOR_SIZE;
				segmentBytes += sectors * VIRTIO_SECTOR_SIZE;
				if (segmentCount < maxSegments && length == 0)
					break;
			}

			// the segment buffer is full, or this was the last range
			physical_entry entry;
			entry.address = info->trim_segments_physical;
			entry.size = segmentCount * sizeof(virtio_blk_discard_write_zeroes);
			status = do_simple_request(info, type, 0, &entry);
			if (status != B_OK)
				return status;

			trimData->trimmed_size += segmentBytes;
			segmentCount = 0;
			segmentBytes = 0;
		}
	}

	return B_OK;
}


//	#pragma mark - device module API


static status_t
init_queue(virtio_block_driver_info* info, request_queue* queue, uint16 index)
{
	queue->info = info;
	queue->index = index;
	B_INITIALIZE_SPINLOCK(&queue->lock);
	queue->completion.Init(queue, "virtio block completion");

	// One slot per ring descriptor; with indirect descriptors each request
	// takes a single one.
	queue->slotCount = info->virtio->queue_size(queue->queue);
	queue->freeSlots = new(std::nothrow) uint16[queue->slotCount];
	queue->slots = new(std::nothrow) request_slot[queue->slotCount];
	if (queue->freeSlots == NULL || queue->slots == NULL)
		return B_NO_MEMORY;

	// 16 bytes header and the status byte, in 32-byte slots
	const size_t slotSize = 32;
	const size_t areaSize = ROUNDUP(queue->slotCount * slotSize, B_PAGE_SIZE);
	uint8* base;
	queue->slotArea = create_area("virtio block requests", (void**)&base,
		B_ANY_KERNEL_ADDRESS, areaSize, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (queue->slotArea < 0)
		return queue->slotArea;

	for (uint16 i = 0; i < queue->slotCount; i++) {
		uint8* address = base + i * slotSize;
		physical_entry entry;
		status_t status = get_memory_map(address, slotSize, &entry, 1);
		if (status != B_OK)
			return status;

		request_slot& slot = queue->slots[i];
		slot.header = (virtio_blk_outhdr*)address;
		slot.headerPhysical = entry.address;
		slot.status = address + sizeof(virtio_blk_outhdr);
		slot.statusPhysical = entry.address + sizeof(virtio_blk_outhdr);
		slot.request = NULL;
		slot.queue = queue;
		slot.index = i;
		queue->freeSlots[i] = queue->slotCount - 1 - i;
	}
	queue->freeCount = queue->slotCount;

	// Optional: without them, small requests lock memory like large ones.
	queue->smallFreeCount = 0;
	queue->smallArea = create_area("virtio block small requests",
		(void**)&queue->smallBuffers, B_ANY_KERNEL_ADDRESS,
		kSmallBufferCount * kSmallRequestSize, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (queue->smallArea >= 0) {
		physical_entry entry;
		if (get_memory_map(queue->smallBuffers, B_PAGE_SIZE, &entry, 1)
				== B_OK) {
			queue->smallPhysical = entry.address;
			for (uint16 i = 0; i < kSmallBufferCount; i++)
				queue->smallFree[queue->smallFreeCount++] = i;
		}
	}

	return info->virtio->queue_setup_interrupt(queue->queue,
		virtio_block_callback, queue);
}


static void
free_queues(virtio_block_driver_info* info)
{
	if (info->queues == NULL)
		return;

	for (uint32 i = 0; i < info->queue_count; i++) {
		request_queue& queue = info->queues[i];
		if (queue.slotArea >= 0)
			delete_area(queue.slotArea);
		if (queue.smallArea >= 0)
			delete_area(queue.smallArea);
		delete[] queue.slots;
		delete[] queue.freeSlots;
	}
	delete[] info->queues;
	info->queues = NULL;
	info->queue_count = 0;
}


static status_t
virtio_block_init_device(void* _info, void** _cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_info;

	device_node* parent = sDeviceManager->get_parent_node(info->node);
	sDeviceManager->get_driver(parent, (driver_module_info **)&info->virtio,
		(void **)&info->virtio_device);
	sDeviceManager->put_node(parent);

	if (info->dma_resource == NULL) {
		info->dma_resource = new(std::nothrow) DMAResource;
		if (info->dma_resource == NULL)
			return B_NO_MEMORY;
	}

	status_t status = info->virtio->negotiate_features(info->virtio_device,
		VIRTIO_BLK_F_SIZE_MAX | VIRTIO_BLK_F_SEG_MAX | VIRTIO_BLK_F_GEOMETRY
			| VIRTIO_BLK_F_RO | VIRTIO_BLK_F_BLK_SIZE
			| VIRTIO_BLK_F_FLUSH | VIRTIO_BLK_F_TOPOLOGY
			| VIRTIO_BLK_F_MQ | VIRTIO_BLK_F_DISCARD
			| VIRTIO_BLK_F_WRITE_ZEROES
			| VIRTIO_FEATURE_RING_INDIRECT_DESC
			| VIRTIO_FEATURE_RING_EVENT_IDX,
		&info->features, &get_feature_name);
	if (status != B_OK)
		return status;

	status = info->virtio->read_device_config(
		info->virtio_device, 0, &info->config,
		sizeof(struct virtio_blk_config));
	if (status != B_OK)
		return status;

	// Data segments per request: the device limit, and what an indirect
	// table (256 entries, two of them for header and status) holds.
	// A device that does not state its limit gets one data segment.
	uint32 maxSegments = 1;
	if ((info->features & VIRTIO_BLK_F_SEG_MAX) != 0) {
		if (info->config.seg_max == 0) {
			ERROR("invalid zero maximum segment count\n");
			return B_BAD_DATA;
		}
		maxSegments = std::min((uint32)254, info->config.seg_max);
	}
	info->virtio->set_indirect_size(info->virtio_device, maxSegments + 2);

	uint32 queueCount = 1;
	if ((info->features & VIRTIO_BLK_F_MQ) != 0 && info->config.num_queues > 1) {
		queueCount = std::min((uint32)info->config.num_queues,
			(uint32)smp_get_num_cpus());
		queueCount = std::min(queueCount, (uint32)MAX_QUEUES);
	}

	::virtio_queue virtioQueues[queueCount];
	status = info->virtio->alloc_queues(info->virtio_device, queueCount,
		virtioQueues, NULL);
	if (status != B_OK) {
		ERROR("queue allocation failed (%s)\n", strerror(status));
		return status;
	}

	info->queues = new(std::nothrow) request_queue[queueCount];
	if (info->queues == NULL) {
		status = B_NO_MEMORY;
		goto err_free_queues;
	}
	info->queue_count = queueCount;
	for (uint32 i = 0; i < queueCount; i++) {
		info->queues[i].queue = virtioQueues[i];
		info->queues[i].slotArea = -1;
		info->queues[i].smallArea = -1;
		info->queues[i].slots = NULL;
		info->queues[i].freeSlots = NULL;
	}

	// A descriptor chain, indirect or not, must not be longer than the
	// queue; it holds header, status, and data descriptors.
	{
		uint16 ringSize = info->virtio->queue_size(virtioQueues[0]);
		if (ringSize <= 2) {
			ERROR("virtqueue size %u is too small\n", ringSize);
			status = B_BAD_DATA;
			goto err_free_queues;
		}
		maxSegments = std::min(maxSegments, (uint32)ringSize - 2);
	}
	info->max_segments = maxSegments;
	info->max_segment_size = UINT32_MAX;
	if ((info->features & VIRTIO_BLK_F_SIZE_MAX) != 0
		&& info->config.size_max != 0)
		info->max_segment_size = info->config.size_max;
	info->max_transfer_size = MAX_TRANSFER_SIZE;

	{
		bool changed = false;
		status = virtio_block_set_capacity(info, &changed);
		if (status != B_OK) {
			ERROR("invalid device configuration: %s\n", strerror(status));
			goto err_free_queues;
		}
	}

	for (uint32 i = 0; i < queueCount; i++) {
		status = init_queue(info, &info->queues[i], i);
		if (status != B_OK)
			goto err_free_queues;
	}

	status = info->virtio->setup_interrupt(info->virtio_device,
		virtio_block_config_callback, info);
	if (status != B_OK)
		goto err_free_queues;

	TRACE_ALWAYS("%" B_PRIu64 " blocks of %" B_PRIu32 " bytes, %" B_PRIu32
		" queues, %" B_PRIu32 " segments per request%s%s%s\n", info->capacity,
		info->block_size, info->queue_count, info->max_segments,
		(info->features & VIRTIO_FEATURE_RING_INDIRECT_DESC) != 0
			? ", indirect" : "",
		(info->features & VIRTIO_FEATURE_RING_EVENT_IDX) != 0
			? ", event index" : "",
		(info->features & VIRTIO_BLK_F_DISCARD) != 0 ? ", discard"
			: (info->features & VIRTIO_BLK_F_WRITE_ZEROES) != 0
				? ", write zeroes" : "");

	*_cookie = info;
	return B_OK;

err_free_queues:
	info->virtio->free_queues(info->virtio_device);
	free_queues(info);
	info->capacity = 0;
	info->block_size = 0;
	info->physical_block_size = 0;
	return status;
}


static void
virtio_block_uninit_device(void* _cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_cookie;

	info->virtio->free_interrupts(info->virtio_device);
	info->virtio->free_queues(info->virtio_device);
	free_queues(info);

	// The next open sets it up again, for the block size it finds then.
	delete info->dma_resource;
	info->dma_resource = NULL;

	info->capacity = 0;
	info->block_size = 0;
	info->physical_block_size = 0;
}


static status_t
virtio_block_open(void* _info, const char* path, int openMode, void** _cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_info;

	if (atomic_get(&info->removed) != 0)
		return ENODEV;

	virtio_block_handle* handle = (virtio_block_handle*)malloc(
		sizeof(virtio_block_handle));
	if (handle == NULL)
		return B_NO_MEMORY;

	handle->info = info;

	*_cookie = handle;
	return B_OK;
}


static status_t
virtio_block_close(void* cookie)
{
	CALLED();
	return B_OK;
}


static status_t
virtio_block_free(void* cookie)
{
	CALLED();
	virtio_block_handle* handle = (virtio_block_handle*)cookie;

	free(handle);
	return B_OK;
}


static status_t
virtio_block_io(void *cookie, io_request *request)
{
	CALLED();
	virtio_block_handle* handle = (virtio_block_handle*)cookie;
	virtio_block_driver_info* info = handle->info;

	// (looked up before the spinlock: it locks the thread)
	const thread_id thread = thread_get_current_thread_id();
	const int32 priority = thread_get_io_priority(thread);

	InterruptsSpinLocker ownersLocker(info->request_owners_lock);

	// Requests may be queued from the notify callbacks of other requests
	// running in this thread; process those after the current one instead
	// of recursing.
	BlockRequestOwner* existingOwner = info->request_owners->Lookup(thread);
	if (existingOwner != NULL) {
		existingOwner->requests_queue.Add(request);
		return B_OK;
	}

	BlockRequestOwner owner;
	owner.team = thread_get_current_thread()->team->id;
	owner.thread = thread;
	owner.priority = priority;
	info->request_owners->InsertUnchecked(&owner);
	ownersLocker.Unlock();

	owner.requests_queue.Add(request);

	while (!owner.requests_queue.IsEmpty()) {
		request = owner.requests_queue.RemoveHead();
		// Requests already submitted still complete: the device stays in
		// its slot until the driver is uninitialized.
		if (atomic_get(&info->removed) != 0)
			request->SetStatusAndNotify(ENODEV);
		else
			do_io(info, request);
		// The request must not be touched anymore: being notified, it may
		// have been deleted already.
	}

	ownersLocker.Lock();
	info->request_owners->Remove(&owner);
	return B_OK;
}


static status_t
virtio_block_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	CALLED();
	virtio_block_handle* handle = (virtio_block_handle*)cookie;
	virtio_block_driver_info* info = handle->info;

	TRACE("ioctl(op = %" B_PRIu32 ")\n", op);

	switch (op) {
		case B_GET_MEDIA_STATUS:
		{
			if (atomic_get(&info->removed) != 0) {
				status_t status = B_DEV_NO_MEDIA;
				return user_memcpy(buffer, &status, sizeof(status));
			}
			user_memcpy(buffer, &info->media_status, sizeof(info->media_status));
			TRACE("B_GET_MEDIA_STATUS: 0x%08" B_PRIx32 "\n", info->media_status);
			info->media_status = B_OK;
			return B_OK;
		}

		case B_GET_DEVICE_SIZE:
		{
			size_t size = info->capacity * info->block_size;
			return user_memcpy(buffer, &size, sizeof(size_t));
		}

		case B_GET_GEOMETRY:
		{
			if (buffer == NULL || length > sizeof(device_geometry))
				return B_BAD_VALUE;

		 	device_geometry geometry;
			status_t status = get_geometry(handle, &geometry);
			if (status != B_OK)
				return status;

			return user_memcpy(buffer, &geometry, length);
		}

		case B_GET_ICON_NAME:
			return user_strlcpy((char*)buffer, "devices/drive-harddisk",
				B_FILE_NAME_LENGTH);

		case B_GET_VECTOR_ICON:
		{
			// TODO: take device type into account!
			device_icon iconData;
			if (length != sizeof(device_icon))
				return B_BAD_VALUE;
			if (user_memcpy(&iconData, buffer, sizeof(device_icon)) != B_OK)
				return B_BAD_ADDRESS;

			if (iconData.icon_size >= (int32)sizeof(kDriveIcon)) {
				if (user_memcpy(iconData.icon_data, kDriveIcon,
						sizeof(kDriveIcon)) != B_OK)
					return B_BAD_ADDRESS;
			}

			iconData.icon_size = sizeof(kDriveIcon);
			return user_memcpy(buffer, &iconData, sizeof(device_icon));
		}

		case B_FLUSH_DRIVE_CACHE:
			if (atomic_get(&info->removed) != 0)
				return ENODEV;
			return virtio_block_flush(info);

		case B_TRIM_DEVICE:
			if (atomic_get(&info->removed) != 0)
				return ENODEV;
			// devfs has copied the data into the kernel
			ASSERT(IS_KERNEL_ADDRESS(buffer));
			return virtio_block_trim(info, (fs_trim_data*)buffer);
	}

	return B_DEV_INVALID_IOCTL;
}


status_t
virtio_block_set_capacity(virtio_block_driver_info* info, bool* _changed)
{
	uint32 blockSize = 512;
	if ((info->features & VIRTIO_BLK_F_BLK_SIZE) != 0)
		blockSize = info->config.blk_size;

	if (blockSize < 512 || blockSize > B_PAGE_SIZE
		|| (blockSize & (blockSize - 1)) != 0) {
		ERROR("invalid logical block size %" B_PRIu32 "\n", blockSize);
		return B_BAD_DATA;
	}

	uint64 physicalBlockSize64 = blockSize;
	if ((info->features & VIRTIO_BLK_F_TOPOLOGY) != 0) {
		if (info->config.topology.physical_block_exp >= 32) {
			ERROR("invalid physical block exponent %u\n",
				info->config.topology.physical_block_exp);
			return B_BAD_DATA;
		}
		physicalBlockSize64 = (uint64)blockSize
			<< info->config.topology.physical_block_exp;
		if (physicalBlockSize64 > UINT32_MAX) {
			ERROR("physical block size %" B_PRIu64 " overflows\n",
				physicalBlockSize64);
			return B_BAD_DATA;
		}
	}
	uint32 physicalBlockSize = (uint32)physicalBlockSize64;

	// Capacity is reported in 512-byte sectors independently of the logical
	// block size. Divide first so large disks cannot overflow the multiplication.
	uint64 capacity = info->config.capacity / (blockSize / 512);

	TRACE("set_capacity(device = %p, capacity = %" B_PRIu64 ", blockSize = %" B_PRIu32 ")\n",
		info, capacity, blockSize);

	if (info->block_size != 0) {
		if (info->block_size != blockSize) {
			ERROR("logical block size changed from %" B_PRIu32 " to %" B_PRIu32 "\n",
				info->block_size, blockSize);
			return B_BAD_DATA;
		}

		bool changed = info->capacity != capacity
			|| info->physical_block_size != physicalBlockSize;
		info->capacity = capacity;
		info->physical_block_size = physicalBlockSize;
		if (_changed != NULL)
			*_changed = changed;
		return B_OK;
	}

	// The DMA resource only serves requests that are not block aligned;
	// they go through its bounce buffers.
	dma_restrictions restrictions;
	memset(&restrictions, 0, sizeof(restrictions));
	restrictions.max_segment_count = info->max_segments;
	if (info->max_segment_size != UINT32_MAX)
		restrictions.max_segment_size = info->max_segment_size;
	restrictions.max_transfer_size = info->max_transfer_size;

	status_t status = info->dma_resource->Init(restrictions, blockSize,
		BOUNCE_BUFFER_COUNT, BOUNCE_BUFFER_COUNT);
	if (status != B_OK) {
		ERROR("initializing DMAResource failed: %s\n", strerror(status));
		return status;
	}

	info->capacity = capacity;
	info->block_size = blockSize;
	info->physical_block_size = physicalBlockSize;
	if (_changed != NULL)
		*_changed = true;
	return B_OK;
}


//	#pragma mark - driver module API


static float
virtio_block_supports_device(device_node *parent)
{
	CALLED();
	const char *bus;
	uint16 deviceType;

	// make sure parent is really the Virtio bus manager
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "virtio"))
		return 0.0;

	// check whether it's really a Direct Access Device
	if (sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK || deviceType != VIRTIO_DEVICE_ID_BLOCK)
		return 0.0;

	TRACE("Virtio block device found!\n");

	return 0.6;
}


static status_t
virtio_block_register_device(device_node *node)
{
	CALLED();

	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Virtio Block"} },
		{ NULL }
	};

	return sDeviceManager->register_node(node, VIRTIO_BLOCK_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
virtio_block_init_driver(device_node *node, void **cookie)
{
	CALLED();

	virtio_block_driver_info* info = new(std::nothrow) virtio_block_driver_info;
	if (info == NULL)
		return B_NO_MEMORY;

	memset((void*)info, 0, sizeof(*info));

	info->media_status = B_OK;
	info->id = -1;
	info->trim_area = -1;
	info->dma_buffers_sem = -1;
	info->dma_resource = new(std::nothrow) DMAResource;
	info->request_owners = new(std::nothrow) RequestOwnerHashTable;
	status_t status = B_NO_MEMORY;
	if (info->dma_resource == NULL || info->request_owners == NULL)
		goto err;

	status = info->request_owners->Init(16);
	if (status != B_OK)
		goto err;

	info->dma_buffers_sem = create_sem(BOUNCE_BUFFER_COUNT,
		"virtio block dma buffers");
	if (info->dma_buffers_sem < 0) {
		status = info->dma_buffers_sem;
		goto err;
	}

	// trim segments; one page
	info->trim_area = create_area("virtio block trim", (void**)&info->trim_segments,
		B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (info->trim_area < 0) {
		status = info->trim_area;
		goto err;
	}
	{
		physical_entry entry;
		status = get_memory_map(info->trim_segments, B_PAGE_SIZE, &entry, 1);
		if (status != B_OK)
			goto err;
		info->trim_segments_physical = entry.address;
	}

	rw_lock_init(&info->rounded_write_lock, "virtio block rounded writes");
	B_INITIALIZE_SPINLOCK(&info->request_owners_lock);
	mutex_init(&info->trim_lock, "virtio block trim");

	info->node = node;

	*cookie = info;
	return B_OK;

err:
	if (info->trim_area >= 0)
		delete_area(info->trim_area);
	if (info->dma_buffers_sem >= 0)
		delete_sem(info->dma_buffers_sem);
	delete info->request_owners;
	delete info->dma_resource;
	delete info;
	return status;
}


static void
virtio_block_uninit_driver(void *_cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_cookie;
	if (info->id >= 0)
		sDeviceManager->free_id(VIRTIO_BLOCK_DEVICE_ID_GENERATOR, info->id);
	rw_lock_destroy(&info->rounded_write_lock);
	mutex_destroy(&info->trim_lock);
	delete_area(info->trim_area);
	delete_sem(info->dma_buffers_sem);
	delete info->request_owners;
	delete info->dma_resource;
	delete info;
}


static status_t
virtio_block_register_child_devices(void* _cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_cookie;
	status_t status;

	int32 id = sDeviceManager->create_id(VIRTIO_BLOCK_DEVICE_ID_GENERATOR);
	if (id < 0)
		return id;
	info->id = id;

	snprintf(info->name, sizeof(info->name),
		"disk/virtual/virtio_block/%" B_PRId32 "/raw", id);

	status = sDeviceManager->publish_device(info->node, info->name,
		VIRTIO_BLOCK_DEVICE_MODULE_NAME);

	return status;
}


/*!	The device was unplugged (its PCI slot is to be ejected). It is taken out
	of devfs, so it cannot be opened again; who has it open gets ENODEV for
	new requests. The driver is uninitialized, and the device leaves its slot,
	once the last of them has closed it.
*/
static void
virtio_block_removed(void* _cookie)
{
	CALLED();
	virtio_block_driver_info* info = (virtio_block_driver_info*)_cookie;

	atomic_set(&info->removed, 1);

	if (info->name[0] != '\0') {
		// unpublishing can close the device
		status_t status = sDeviceManager->unpublish_device(info->node,
			info->name);
		if (status != B_OK) {
			ERROR("unpublishing %s failed: %s\n", info->name,
				strerror(status));
		}
	}
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ NULL }
};

struct device_module_info sVirtioBlockDevice = {
	{
		VIRTIO_BLOCK_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	virtio_block_init_device,
	virtio_block_uninit_device,
	NULL, // remove,

	virtio_block_open,
	virtio_block_close,
	virtio_block_free,
	NULL,	// read
	NULL,	// write
	virtio_block_io,
	virtio_block_ioctl,

	NULL,	// select
	NULL,	// deselect
};

struct driver_module_info sVirtioBlockDriver = {
	{
		VIRTIO_BLOCK_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	virtio_block_supports_device,
	virtio_block_register_device,
	virtio_block_init_driver,
	virtio_block_uninit_driver,
	virtio_block_register_child_devices,
	NULL,	// rescan
	virtio_block_removed,
};

module_info* modules[] = {
	(module_info*)&sVirtioBlockDriver,
	(module_info*)&sVirtioBlockDevice,
	NULL
};

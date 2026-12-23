/*
 * Copyright 2004-2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include "vnode_store.h"

#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include <AutoDeleter.h>
#include <KernelExport.h>
#include <fs_cache.h>

#include <condition_variable.h>
#include <driver_settings.h>
#include <file_cache.h>
#include <generic_syscall.h>
#include <low_resource_manager.h>
#include <thread.h>
#include <util/AutoLock.h>
#include <util/kernel_cpp.h>
#include <vfs.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/VMCache.h>

#include "IORequest.h"
#include "../vm/ModifiedPageQueue.h"


//#define TRACE_FILE_CACHE
#ifdef TRACE_FILE_CACHE
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif

// maximum number of iovecs per request
#define MAX_IO_VECS			32	// 128 kB

#define BYPASS_IO_SIZE		65536
#define LAST_ACCESSES		3

struct file_cache_ref {
	VMCache			*cache;
	struct vnode	*vnode;
	off_t			last_access[LAST_ACCESSES];
		// TODO: it would probably be enough to only store the least
		//	significant 31 bits, and make this uint32 (one bit for
		//	write vs. read)
	int32			last_access_index;
	uint16			disabled_count;
	bool			write_throttled;
		// writes wait for the modified page quota, see
		// file_cache_set_write_throttled()

	// The file's blocks in [unwritten_start, unwritten_end) may still hold
	// whatever they held before the file system allocated them: the file
	// grew there, but the file system has not filled the range yet (see
	// file_cache_set_size_unwritten()). Data read from the file in that
	// range is replaced by zeros before anyone gets to see it. Protected by
	// the cache lock; the range is empty if unwritten_start >= unwritten_end.
	off_t			unwritten_start;
	off_t			unwritten_end;

	// Reads that don't go through a busy page of the cache (they bypass it,
	// or they read for a private mapping) can't stop the file system from
	// filling the unwritten range and clearing it while they read: they
	// register here, and clearing the range waits for those that started
	// before it was marked (whose generation is older), so that what they
	// read there is zeroed as well. Protected by the cache lock.
	int32			unwritten_generation;
	DoublyLinkedList<file_cache_uncached_read> uncached_reads;
	ConditionVariable uncached_reads_done;

	inline bool HasUnwritten() const
	{
		return unwritten_start < unwritten_end;
	}

	inline void SetLastAccess(int32 index, off_t access, bool isWrite)
	{
		// we remember writes as negative offsets
		last_access[index] = isWrite ? -access : access;
	}

	inline off_t LastAccess(int32 index, bool isWrite) const
	{
		return isWrite ? -last_access[index] : last_access[index];
	}

	inline uint32 LastAccessPageOffset(int32 index, bool isWrite)
	{
		return LastAccess(index, isWrite) >> PAGE_SHIFT;
	}
};

class PrecacheIO : public AsyncIOCallback {
public:
								PrecacheIO(file_cache_ref* ref, off_t offset,
									generic_size_t size);
								~PrecacheIO();

			status_t			Prepare(vm_page_reservation* reservation);
			void				ReadAsync();

	virtual	void				IOFinished(status_t status,
									bool partialTransfer,
									generic_size_t bytesTransferred);

private:
			file_cache_ref*		fRef;
			VMCache*			fCache;
			vm_page**			fPages;
			size_t				fPageCount;
			ConditionVariable*	fBusyConditions;
			generic_io_vec*		fVecs;
			off_t				fOffset;
			uint32				fVecCount;
			generic_size_t		fSize;
};

typedef status_t (*cache_func)(file_cache_ref* ref, void* cookie, off_t offset,
	int32 pageOffset, addr_t buffer, size_t bufferSize, bool useBuffer,
	vm_page_reservation* reservation, size_t reservePages);

static void add_to_iovec(generic_io_vec* vecs, uint32 &index, uint32 max,
	generic_addr_t address, generic_size_t size);
static void zero_unwritten_page(file_cache_ref* ref, vm_page* page,
	off_t offset);


static struct cache_module_info* sCacheModule;


static const uint32 kZeroVecCount = 32;
static const size_t kZeroVecSize = kZeroVecCount * B_PAGE_SIZE;
static phys_addr_t sZeroPage;
static generic_io_vec sZeroVecs[kZeroVecCount];


//	#pragma mark -


PrecacheIO::PrecacheIO(file_cache_ref* ref, off_t offset, generic_size_t size)
	:
	fRef(ref),
	fCache(ref->cache),
	fPages(NULL),
	fVecs(NULL),
	fOffset(offset),
	fVecCount(0),
	fSize(size)
{
	fPageCount = (size + B_PAGE_SIZE - 1) / B_PAGE_SIZE;
	fCache->AcquireRefLocked();
	fCache->AcquireStoreRef();
}


PrecacheIO::~PrecacheIO()
{
	delete[] fPages;
	delete[] fVecs;
	fCache->ReleaseStoreRef();
	fCache->ReleaseRef();
}


status_t
PrecacheIO::Prepare(vm_page_reservation* reservation)
{
	if (fPageCount == 0)
		return B_BAD_VALUE;

	fPages = new(std::nothrow) vm_page*[fPageCount];
	if (fPages == NULL)
		return B_NO_MEMORY;

	fVecs = new(std::nothrow) generic_io_vec[fPageCount];
	if (fVecs == NULL)
		return B_NO_MEMORY;

	// allocate pages for the cache and mark them busy
	uint32 i = 0;
	for (generic_size_t pos = 0; pos < fSize; pos += B_PAGE_SIZE) {
		vm_page* page = vm_page_allocate_page(reservation,
			PAGE_STATE_CACHED | VM_PAGE_ALLOC_BUSY);
		page->busy_io = true;

		fCache->InsertPage(page, fOffset + pos);
		DEBUG_PAGE_ACCESS_END(page);

		add_to_iovec(fVecs, fVecCount, fPageCount,
			page->physical_page_number * B_PAGE_SIZE, B_PAGE_SIZE);
		fPages[i++] = page;
	}

	return B_OK;
}


void
PrecacheIO::ReadAsync()
{
	// This object is going to be deleted after the I/O request has been
	// fulfilled
	vfs_asynchronous_read_pages(fRef->vnode, NULL, fOffset, fVecs, fVecCount,
		fSize, B_PHYSICAL_IO_REQUEST, this);
}


void
PrecacheIO::IOFinished(status_t status, bool partialTransfer,
	generic_size_t bytesTransferred)
{
	fCache->Lock();

	// Make successfully loaded pages accessible again (partially
	// transferred pages are considered failed)
	phys_size_t pagesTransferred
		= (bytesTransferred + B_PAGE_SIZE - 1) / B_PAGE_SIZE;

	if ((fOffset + (off_t)bytesTransferred) > fCache->virtual_end)
		bytesTransferred = fCache->virtual_end - fOffset;

	for (uint32 i = 0; i < pagesTransferred; i++) {
		DEBUG_PAGE_ACCESS_START(fPages[i]);

		if (i == pagesTransferred - 1
			&& (bytesTransferred % B_PAGE_SIZE) != 0) {
			// clear partial page
			size_t bytesTouched = bytesTransferred % B_PAGE_SIZE;
			vm_memset_physical(
				((phys_addr_t)fPages[i]->physical_page_number << PAGE_SHIFT)
					+ bytesTouched,
				0, B_PAGE_SIZE - bytesTouched);
		}

		if (!fPages[i]->busy_io) {
			// The busy_io flag was cleared. Let the cache handle the rest.
			fCache->FreeRemovedPage(fPages[i]);
			continue;
		}

		// the file system may not have filled this part of the file yet
		zero_unwritten_page(fRef, fPages[i], fOffset + i * B_PAGE_SIZE);

		fPages[i]->busy_io = false;
		fCache->MarkPageUnbusy(fPages[i]);
		DEBUG_PAGE_ACCESS_END(fPages[i]);
	}

	// Free pages after failed I/O
	for (uint32 i = pagesTransferred; i < fPageCount; i++) {
		DEBUG_PAGE_ACCESS_START(fPages[i]);
		if (!fPages[i]->busy_io) {
			fCache->FreeRemovedPage(fPages[i]);
			continue;
		}

		fCache->NotifyPageEvents(fPages[i], PAGE_EVENT_NOT_BUSY);
		fCache->RemovePage(fPages[i]);
		vm_page_free(fCache, fPages[i]);
	}

	fCache->Unlock();
	delete this;
}


//	#pragma mark -


static void
add_to_iovec(generic_io_vec* vecs, uint32 &index, uint32 max,
	generic_addr_t address, generic_size_t size)
{
	if (index > 0 && vecs[index - 1].base + vecs[index - 1].length == address) {
		// the iovec can be combined with the previous one
		vecs[index - 1].length += size;
		return;
	}

	if (index == max)
		panic("no more space for iovecs!");

	// we need to start a new iovec
	vecs[index].base = address;
	vecs[index].length = size;
	index++;
}


/*!	Replaces with zeros what \a vecs, which hold the file's data from
	\a offset on, contain of the range [start, end). With \a physical, the
	vecs' bases are physical addresses, else kernel addresses.
*/
static void
zero_range(off_t start, off_t end, off_t offset, const generic_io_vec* vecs,
	size_t count, bool physical)
{
	for (size_t i = 0; i < count && offset < end; i++) {
		const off_t vecEnd = offset + (off_t)vecs[i].length;
		const off_t from = max_c(offset, start);
		const off_t to = min_c(vecEnd, end);
		if (from < to) {
			const generic_addr_t address = vecs[i].base + (from - offset);
			if (physical)
				vm_memset_physical(address, 0, to - from);
			else
				memset((void*)(addr_t)address, 0, to - from);
		}
		offset = vecEnd;
	}
}


/*!	Replaces with zeros what \a page, which holds the file's data at
	\a offset, read from the file's unwritten range. The cache must be locked.
*/
static void
zero_unwritten_page(file_cache_ref* ref, vm_page* page, off_t offset)
{
	if (!ref->HasUnwritten())
		return;

	generic_io_vec vec;
	vec.base = (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;
	vec.length = B_PAGE_SIZE;
	zero_range(ref->unwritten_start, ref->unwritten_end, offset, &vec, 1,
		true);
}


/*!	Replaces with zeros what \a buffer, which holds \a size bytes of the
	file's data from \a offset on, contains of the range [start, end).
	\a buffer may be a user address; the cache must not be locked.
*/
static status_t
zero_range_in_buffer(off_t start, off_t end, off_t offset, addr_t buffer,
	size_t size)
{
	const off_t from = max_c(offset, start);
	const off_t to = min_c(offset + (off_t)size, end);
	if (from >= to)
		return B_OK;

	void* address = (void*)(buffer + (from - offset));
	if (IS_USER_ADDRESS(buffer))
		return user_memset(address, 0, to - from);

	memset(address, 0, to - from);
	return B_OK;
}



static inline bool
access_is_sequential(file_cache_ref* ref)
{
	return ref->last_access[ref->last_access_index] != 0;
}


static inline void
push_access(file_cache_ref* ref, off_t offset, generic_size_t bytes,
	bool isWrite)
{
	TRACE(("%p: push %lld, %ld, %s\n", ref, offset, bytes,
		isWrite ? "write" : "read"));

	int32 index = ref->last_access_index;
	int32 previous = index - 1;
	if (previous < 0)
		previous = LAST_ACCESSES - 1;

	if (offset != ref->LastAccess(previous, isWrite))
		ref->last_access[previous] = 0;

	ref->SetLastAccess(index, offset + bytes, isWrite);

	if (++index >= LAST_ACCESSES)
		index = 0;
	ref->last_access_index = index;
}


static void
reserve_pages(file_cache_ref* ref, vm_page_reservation* reservation,
	size_t reservePages, bool isWrite)
{
	if (low_resource_state(B_KERNEL_RESOURCE_PAGES) != B_NO_LOW_RESOURCE) {
		VMCache* cache = ref->cache;
		cache->Lock();

		if (cache->consumers.IsEmpty() && cache->areas.IsEmpty()
			&& access_is_sequential(ref)) {
			// we are not mapped, and we're accessed sequentially

			if (isWrite) {
				// Just write some pages back, and actually wait until they
				// have been written back in order to relieve the page pressure
				// a bit.
				int32 index = ref->last_access_index;
				int32 previous = index - 1;
				if (previous < 0)
					previous = LAST_ACCESSES - 1;

				vm_page_write_modified_page_range(cache,
					ref->LastAccessPageOffset(previous, true),
					ref->LastAccessPageOffset(index, true));
			} else {
				// free some pages from our cache
				// TODO: start with oldest
				uint32 left = reservePages;
				vm_page* page;
				for (VMCachePagesTree::Iterator it = cache->pages.GetIterator();
						(page = it.Next()) != NULL && left > 0;) {
					if (page->State() == PAGE_STATE_CACHED && !page->busy) {
						DEBUG_PAGE_ACCESS_START(page);
						ASSERT(!page->IsMapped());
						ASSERT(!page->modified);
						cache->RemovePage(page);
						vm_page_free(cache, page);
						left--;
					}
				}
			}
		}
		cache->Unlock();
	}

	vm_page_reserve_pages(reservation, reservePages, VM_PRIORITY_USER);
}


static inline status_t
read_pages_and_clear_partial(file_cache_ref* ref, void* cookie, off_t offset,
	const generic_io_vec* vecs, size_t count, uint32 flags,
	generic_size_t* _numBytes)
{
	generic_size_t bytesUntouched = *_numBytes;

	status_t status = vfs_read_pages(ref->vnode, cookie, offset, vecs, count,
		flags, _numBytes);

	// The file may have been shortened meanwhile, even to before the offset.
	// Nothing of what we have belongs to it then.
	const off_t fileSize = ref->cache->virtual_end;
	generic_size_t bytesEnd = *_numBytes;
	if (offset >= fileSize)
		bytesEnd = 0;
	else if (offset + (off_t)bytesEnd > fileSize)
		bytesEnd = fileSize - offset;

	if (status == B_OK && bytesEnd < bytesUntouched) {
		// Clear out any leftovers that were not touched by the above read.
		// We're doing this here so that not every file system/device has to
		// implement this.
		bytesUntouched -= bytesEnd;

		for (int32 i = count; i-- > 0 && bytesUntouched != 0; ) {
			generic_size_t length = min_c(bytesUntouched, vecs[i].length);
			vm_memset_physical(vecs[i].base + vecs[i].length - length, 0,
				length);

			bytesUntouched -= length;
		}
	}

	return status;
}


/*!	Reads the requested amount of data into the cache, and allocates
	pages needed to fulfill that request. This function is called by cache_io().
	It can only handle a certain amount of bytes, and the caller must make
	sure that it matches that criterion.
	The cache_ref lock must be held when calling this function; during
	operation it will unlock the cache, though.
*/
static status_t
read_into_cache(file_cache_ref* ref, void* cookie, off_t offset,
	int32 pageOffset, addr_t buffer, size_t bufferSize, bool useBuffer,
	vm_page_reservation* reservation, size_t reservePages)
{
	TRACE(("read_into_cache(offset = %lld, pageOffset = %ld, buffer = %#lx, "
		"bufferSize = %lu\n", offset, pageOffset, buffer, bufferSize));

	VMCache* cache = ref->cache;

	// TODO: We're using way too much stack! Rather allocate a sufficiently
	// large chunk on the heap.
	generic_io_vec vecs[MAX_IO_VECS];
	uint32 vecCount = 0;

	generic_size_t numBytes = PAGE_ALIGN(pageOffset + bufferSize);
	vm_page* pages[MAX_IO_VECS];
	int32 pageIndex = 0;

	// allocate pages for the cache and mark them busy
	for (generic_size_t pos = 0; pos < numBytes; pos += B_PAGE_SIZE) {
		vm_page* page = pages[pageIndex++] = vm_page_allocate_page(
			reservation, PAGE_STATE_CACHED | VM_PAGE_ALLOC_BUSY);
		page->busy_io = true;

		cache->InsertPage(page, offset + pos);
		DEBUG_PAGE_ACCESS_END(page);

		add_to_iovec(vecs, vecCount, MAX_IO_VECS,
			page->physical_page_number * B_PAGE_SIZE, B_PAGE_SIZE);
			// TODO: check if the array is large enough (currently panics)!
	}

	push_access(ref, offset, bufferSize, false);
	cache->Unlock();
	vm_page_unreserve_pages(reservation);

	// read file into reserved pages
	status_t status = read_pages_and_clear_partial(ref, cookie, offset, vecs,
		vecCount, B_PHYSICAL_IO_REQUEST, &numBytes);
	if (status != B_OK) {
		// reading failed, free allocated pages

		dprintf("file_cache: read pages failed: %s\n", strerror(status));

		cache->Lock();

		for (int32 i = 0; i < pageIndex; i++) {
			DEBUG_PAGE_ACCESS_START(pages[i]);
			if (!pages[i]->busy_io) {
				cache->FreeRemovedPage(pages[i]);
				continue;
			}

			cache->NotifyPageEvents(pages[i], PAGE_EVENT_NOT_BUSY);
			cache->RemovePage(pages[i]);
			vm_page_free(cache, pages[i]);
		}

		return status;
	}

	// Check what we read before anyone gets to see it. A truncation may have
	// removed pages from the cache meanwhile (it clears their busy_io flag),
	// and their blocks may have been freed before we read them, and even
	// given to the file again when it grew, or to another file. After a
	// truncation and a regrowth, the file holds zeros there. And the file
	// system may not have filled the blocks of a range the file just grew
	// by. That range cannot be filled, and its unwritten state cleared,
	// while our pages in it are busy, so checking it now is enough.
	cache->Lock();
	for (int32 i = 0; i < pageIndex; i++) {
		if (!pages[i]->busy_io) {
			vm_memset_physical(
				(phys_addr_t)pages[i]->physical_page_number * B_PAGE_SIZE, 0,
				B_PAGE_SIZE);
		} else
			zero_unwritten_page(ref, pages[i], offset + i * B_PAGE_SIZE);
	}
	cache->Unlock();

	// copy the pages if needed
	for (int32 i = 0; i < pageIndex; i++) {
		if (useBuffer && bufferSize != 0) {
			size_t bytes = min_c(bufferSize, (size_t)B_PAGE_SIZE - pageOffset);

			status = vm_memcpy_from_physical((void*)buffer,
				pages[i]->physical_page_number * B_PAGE_SIZE + pageOffset,
				bytes, IS_USER_ADDRESS(buffer));
			if (status != B_OK)
				break;

			buffer += bytes;
			bufferSize -= bytes;
			pageOffset = 0;
		}
	}

	reserve_pages(ref, reservation, reservePages, false);
	cache->Lock();

	// make the pages accessible in the cache
	for (int32 i = pageIndex; i-- > 0;) {
		DEBUG_PAGE_ACCESS_START(pages[i]);
		if (!pages[i]->busy_io) {
			cache->FreeRemovedPage(pages[i]);
			continue;
		}

		pages[i]->busy_io = false;
		cache->MarkPageUnbusy(pages[i]);
		DEBUG_PAGE_ACCESS_END(pages[i]);
	}

	return status;
}


/*!	Registers a read of the file that doesn't go through a busy page of the
	cache, before it reads anything. It remembers the unwritten range as it
	is now; a range that is marked later can't be cleared before
	file_cache_end_uncached_read(). So, between the two, every range the
	read may have read unfilled blocks of is known. The cache must be locked.
*/
static void
begin_uncached_read(file_cache_ref* ref, file_cache_uncached_read* read)
{
	read->generation = ref->unwritten_generation;
	read->unwritten_start = ref->unwritten_start;
	read->unwritten_end = ref->unwritten_end;
	ref->uncached_reads.Add(read);
}


/*!	Ends a read registered with begin_uncached_read(). Afterwards, \a read
	holds the unwritten range as it is now: what the read got from that
	range, and from the range it held before, has to be zeroed.
	The cache must be locked.
*/
static void
end_uncached_read(file_cache_ref* ref, file_cache_uncached_read* read,
	off_t& _startBefore, off_t& _endBefore)
{
	ref->uncached_reads.Remove(read);

	_startBefore = read->unwritten_start;
	_endBefore = read->unwritten_end;
	read->unwritten_start = ref->unwritten_start;
	read->unwritten_end = ref->unwritten_end;

	if (read->generation != ref->unwritten_generation)
		ref->uncached_reads_done.NotifyAll();
}


/*!	Returns whether a read registered before the current unwritten range was
	marked is still in flight. The cache must be locked.
*/
static bool
has_older_uncached_reads(file_cache_ref* ref)
{
	for (DoublyLinkedList<file_cache_uncached_read>::Iterator it
			= ref->uncached_reads.GetIterator();
			file_cache_uncached_read* read = it.Next();) {
		if (read->generation != ref->unwritten_generation)
			return true;
	}
	return false;
}


/*!	Reads the file into \a buffer directly, bypassing the cache, and zeros
	what it read from the file's unwritten range, as it was before and after
	the read (see begin_uncached_read()). The cache must not be locked.
*/
static status_t
read_uncached(file_cache_ref* ref, void* cookie, off_t offset, addr_t buffer,
	generic_size_t* _size)
{
	file_cache_uncached_read read;
	ref->cache->Lock();
	begin_uncached_read(ref, &read);
	ref->cache->Unlock();

	generic_io_vec vec;
	vec.base = buffer;
	vec.length = *_size;
	status_t status = vfs_read_pages(ref->vnode, cookie, offset, &vec, 1, 0,
		_size);

	off_t startBefore, endBefore;
	ref->cache->Lock();
	end_uncached_read(ref, &read, startBefore, endBefore);
	ref->cache->Unlock();

	if (status != B_OK)
		return status;

	status = zero_range_in_buffer(startBefore, endBefore, offset, buffer,
		*_size);
	if (status == B_OK) {
		status = zero_range_in_buffer(read.unwritten_start,
			read.unwritten_end, offset, buffer, *_size);
	}
	return status;
}


static status_t
read_from_file(file_cache_ref* ref, void* cookie, off_t offset,
	int32 pageOffset, addr_t buffer, size_t bufferSize, bool useBuffer,
	vm_page_reservation* reservation, size_t reservePages)
{
	TRACE(("read_from_file(offset = %lld, pageOffset = %ld, buffer = %#lx, "
		"bufferSize = %lu\n", offset, pageOffset, buffer, bufferSize));

	if (!useBuffer)
		return B_OK;

	push_access(ref, offset, bufferSize, false);
	ref->cache->Unlock();
	vm_page_unreserve_pages(reservation);

	generic_size_t toRead = bufferSize;
	status_t status = read_uncached(ref, cookie, offset + pageOffset, buffer,
		&toRead);

	if (status == B_OK && toRead < bufferSize) {
		// The file got shorter since the size of the request was checked.
		// Clear what was not read, like read_into_cache() does.
		void* rest = (void*)(buffer + toRead);
		if (IS_USER_ADDRESS(buffer))
			status = user_memset(rest, 0, bufferSize - toRead);
		else
			memset(rest, 0, bufferSize - toRead);
	}

	if (status == B_OK)
		reserve_pages(ref, reservation, reservePages, false);

	ref->cache->Lock();

	return status;
}


/*!	Like read_into_cache() but writes data into the cache.
	To preserve data consistency, it might also read pages into the cache,
	though, if only a partial page gets written.
	The same restrictions apply.
*/
static status_t
write_to_cache(file_cache_ref* ref, void* cookie, off_t offset,
	int32 pageOffset, addr_t buffer, size_t bufferSize, bool useBuffer,
	vm_page_reservation* reservation, size_t reservePages)
{
	// TODO: We're using way too much stack! Rather allocate a sufficiently
	// large chunk on the heap.
	generic_io_vec vecs[MAX_IO_VECS];
	uint32 vecCount = 0;
	generic_size_t numBytes = PAGE_ALIGN(pageOffset + bufferSize);
	vm_page* pages[MAX_IO_VECS];
	int32 pageIndex = 0;
	status_t status = B_OK;

	// ToDo: this should be settable somewhere
	bool writeThrough = false;

	// allocate pages for the cache and mark them busy
	for (generic_size_t pos = 0; pos < numBytes; pos += B_PAGE_SIZE) {
		// TODO: if space is becoming tight, and this cache is already grown
		//	big - shouldn't we better steal the pages directly in that case?
		//	(a working set like approach for the file cache)
		vm_page* page = pages[pageIndex++] = vm_page_allocate_page(
			reservation, PAGE_STATE_CACHED | VM_PAGE_ALLOC_BUSY);
		page->busy_io = true;

		ref->cache->InsertPage(page, offset + pos);

		page->modified = !writeThrough;
		if (!writeThrough)
			vm_page_set_state(page, PAGE_STATE_MODIFIED);

		DEBUG_PAGE_ACCESS_END(page);

		add_to_iovec(vecs, vecCount, MAX_IO_VECS,
			page->physical_page_number * B_PAGE_SIZE, B_PAGE_SIZE);
	}

	// Partially written pages are read from the file first; what they read
	// from its unwritten range has to be cleared. Writers serialize with the
	// file system filling that range, so it cannot change meanwhile.
	const off_t unwrittenStart = ref->unwritten_start;
	const off_t unwrittenEnd = ref->unwritten_end;

	push_access(ref, offset, bufferSize, true);
	ref->cache->Unlock();
	vm_page_unreserve_pages(reservation);

	// copy contents (and read in partially written pages first)

	if (pageOffset != 0) {
		// This is only a partial write, so we have to read the rest of the page
		// from the file to have consistent data in the cache
		generic_io_vec readVec = { vecs[0].base, B_PAGE_SIZE };
		generic_size_t bytesRead = B_PAGE_SIZE;

		status = vfs_read_pages(ref->vnode, cookie, offset, &readVec, 1,
			B_PHYSICAL_IO_REQUEST, &bytesRead);

		if (status == B_OK && bytesRead < B_PAGE_SIZE) {
			// the space beyond the file size needs to be cleaned
			vm_memset_physical(vecs[0].base + bytesRead, 0,
				B_PAGE_SIZE - bytesRead);
		}
		if (status == B_OK) {
			zero_range(unwrittenStart, unwrittenEnd, offset, &readVec, 1,
				true);
		}
	}

	size_t lastPageOffset = (pageOffset + bufferSize) % B_PAGE_SIZE;
	if (status == B_OK && lastPageOffset != 0) {
		// get the last page in the I/O vectors
		generic_addr_t last = vecs[vecCount - 1].base
			+ vecs[vecCount - 1].length - B_PAGE_SIZE;

		if ((off_t)(offset + pageOffset + bufferSize) == ref->cache->virtual_end) {
			// the space in the page after this write action needs to be cleaned
			vm_memset_physical(last + lastPageOffset, 0,
				B_PAGE_SIZE - lastPageOffset);
		} else {
			// the end of this write does not happen on a page boundary, so we
			// need to fetch the last page before we can update it
			generic_io_vec readVec = { last, B_PAGE_SIZE };
			generic_size_t bytesRead = B_PAGE_SIZE;

			const off_t lastOffset
				= PAGE_ALIGN(offset + pageOffset + bufferSize) - B_PAGE_SIZE;
			status = vfs_read_pages(ref->vnode, cookie, lastOffset,
				&readVec, 1, B_PHYSICAL_IO_REQUEST, &bytesRead);

			if (status == B_OK && bytesRead < B_PAGE_SIZE) {
				// the space beyond the file size needs to be cleaned
				vm_memset_physical(last + bytesRead, 0,
					B_PAGE_SIZE - bytesRead);
			}
			if (status == B_OK) {
				readVec.base = last;
				readVec.length = B_PAGE_SIZE;
				zero_range(unwrittenStart, unwrittenEnd, lastOffset, &readVec,
					1, true);
			}
		}
	}

	if (status == B_OK) {
		for (uint32 i = 0; i < vecCount; i++) {
			generic_addr_t base = vecs[i].base;
			generic_size_t bytes = min_c((generic_size_t)bufferSize,
				generic_size_t(vecs[i].length - pageOffset));

			if (useBuffer) {
				// copy data from user buffer
				status = vm_memcpy_to_physical(base + pageOffset, (void*)buffer, bytes,
					IS_USER_ADDRESS(buffer));
			} else {
				// clear buffer instead
				vm_memset_physical(base + pageOffset, 0, bytes);
			}
			if (status != B_OK)
				break;

			bufferSize -= bytes;
			if (bufferSize == 0)
				break;

			buffer += bytes;
			pageOffset = 0;
		}
	}

	if (status == B_OK && writeThrough) {
		// write cached pages back to the file if we were asked to do that
		status = vfs_write_pages(ref->vnode, cookie, offset, vecs,
			vecCount, B_PHYSICAL_IO_REQUEST, &numBytes);
	}

	if (status == B_OK)
		reserve_pages(ref, reservation, reservePages, true);

	ref->cache->Lock();

	// make the pages accessible in the cache, or remove them if we failed
	for (int32 i = pageIndex; i-- > 0; ) {
		DEBUG_PAGE_ACCESS_START(pages[i]);
		if (!pages[i]->busy_io) {
			ref->cache->FreeRemovedPage(pages[i]);
			continue;
		}

		pages[i]->busy_io = false;
		if (status == B_OK) {
			ref->cache->MarkPageUnbusy(pages[i]);
			DEBUG_PAGE_ACCESS_END(pages[i]);
		} else {
			pages[i]->modified = false;
			vm_page_set_state(pages[i], PAGE_STATE_CACHED);
			ref->cache->NotifyPageEvents(pages[i], PAGE_EVENT_NOT_BUSY);
			ref->cache->RemovePage(pages[i]);
			vm_page_free_etc(ref->cache, pages[i], reservation);
		}
	}

	return status;
}


static status_t
write_zeros_to_file(struct vnode* vnode, void* cookie, off_t offset,
	size_t* _size)
{
	size_t size = *_size;
	status_t status = B_OK;
	while (size > 0) {
		generic_size_t length = min_c(size, kZeroVecSize);
		generic_io_vec* vecs = sZeroVecs;
		generic_io_vec vec;
		size_t count = kZeroVecCount;
		if (length != kZeroVecSize) {
			if (length > B_PAGE_SIZE) {
				length = ROUNDDOWN(length, B_PAGE_SIZE);
				count = length / B_PAGE_SIZE;
			} else {
				vec.base = sZeroPage;
				vec.length = length;
				vecs = &vec;
				count = 1;
			}
		}

		status = vfs_write_pages(vnode, cookie, offset,
			vecs, count, B_PHYSICAL_IO_REQUEST, &length);
		if (status != B_OK || length == 0)
			break;

		offset += length;
		size -= length;
	}

	*_size = *_size - size;
	return status;
}


static status_t
write_to_file(file_cache_ref* ref, void* cookie, off_t offset, int32 pageOffset,
	addr_t buffer, size_t bufferSize, bool useBuffer,
	vm_page_reservation* reservation, size_t reservePages)
{
	push_access(ref, offset, bufferSize, true);
	ref->cache->Unlock();
	vm_page_unreserve_pages(reservation);

	status_t status = B_OK;

	if (!useBuffer) {
		status = write_zeros_to_file(ref->vnode, cookie, offset + pageOffset,
			&bufferSize);
	} else {
		generic_io_vec vec;
		vec.base = buffer;
		vec.length = bufferSize;
		generic_size_t toWrite = bufferSize;
		status = vfs_write_pages(ref->vnode, cookie, offset + pageOffset,
			&vec, 1, 0, &toWrite);
	}

	if (status == B_OK)
		reserve_pages(ref, reservation, reservePages, true);

	ref->cache->Lock();

	return status;
}


static inline status_t
satisfy_cache_io(file_cache_ref* ref, void* cookie, cache_func function,
	off_t offset, addr_t buffer, bool useBuffer, int32 &pageOffset,
	size_t bytesLeft, size_t &reservePages, off_t &lastOffset,
	addr_t &lastBuffer, int32 &lastPageOffset, size_t &lastLeft,
	size_t &lastReservedPages, vm_page_reservation* reservation)
{
	if (lastBuffer == buffer)
		return B_OK;

	size_t requestSize = buffer - lastBuffer;
	reservePages = min_c(MAX_IO_VECS, (lastLeft - requestSize
		+ lastPageOffset + B_PAGE_SIZE - 1) >> PAGE_SHIFT);

	status_t status = function(ref, cookie, lastOffset, lastPageOffset,
		lastBuffer, requestSize, useBuffer, reservation, reservePages);
	if (status == B_OK) {
		lastReservedPages = reservePages;
		lastBuffer = buffer;
		lastLeft = bytesLeft;
		lastOffset = offset;
		lastPageOffset = 0;
		pageOffset = 0;
	}
	return status;
}


static status_t
do_cache_io(void* _cacheRef, void* cookie, off_t offset, addr_t buffer,
	size_t* _size, bool doWrite)
{
	if (_cacheRef == NULL)
		panic("cache_io() called with NULL ref!\n");

	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	VMCache* cache = ref->cache;

	const bool useBuffer = buffer != 0;
	const off_t startOffset = offset;
	const size_t size = *_size;

	TRACE(("cache_io(ref = %p, offset = %lld, buffer = %p, size = %lu, %s)\n",
		ref, offset, (void*)buffer, size, doWrite ? "write" : "read"));

	int32 pageOffset = offset & (B_PAGE_SIZE - 1);
	offset -= pageOffset;

	// "offset" and "lastOffset" are always aligned to B_PAGE_SIZE,
	// the "last*" variables always point to the end of the last
	// satisfied request part

	const uint32 kMaxChunkSize = MAX_IO_VECS * B_PAGE_SIZE;

	size_t lastReservedPages = min_c(MAX_IO_VECS, (pageOffset + size
		+ B_PAGE_SIZE - 1) >> PAGE_SHIFT);
	vm_page_reservation reservation;
	reserve_pages(ref, &reservation, lastReservedPages, doWrite);
	CObjectDeleter<vm_page_reservation, void, vm_page_unreserve_pages>
		pagesUnreserver(&reservation);

	AutoLocker<VMCache> locker(cache);

	ModifiedPageQueue* modifiedQueue = NULL;
	if (doWrite) {
		modifiedQueue = cache->ModifiedQueue();
		if (modifiedQueue == NULL)
			modifiedQueue = vm_page_default_modified_queue();
	}

	size_t bytesLeft = size, lastLeft = size;
	int32 lastPageOffset = pageOffset;
	addr_t lastBuffer = buffer;
	off_t lastOffset = offset;
	size_t reservePages = 0;
	size_t pagesProcessed = 0;
	cache_func function = NULL;

	auto partial = [&](status_t error) -> status_t {
		if (lastOffset > startOffset) {
			// don't return the error, but treat this as a partial read/write
			*_size = lastOffset - startOffset;

			// unless cache_io() can retry the rest: a fault on the buffer
			// may have failed only because it could not wait for a page
			if (error == B_BUSY || error == B_BAD_ADDRESS)
				return error;
			return B_OK;
		}

		return error;
	};

	status_t status = B_OK;
	bool fillOverQuota = false;
	while (bytesLeft > 0) {
		// periodic rechecks
		if ((pagesProcessed % MAX_IO_VECS) == 0) {
			// Re-evaluate the low memory situation and select the
			// read/write hook accordingly
			if (size >= BYPASS_IO_SIZE
				&& low_resource_state(B_KERNEL_RESOURCE_PAGES)
					!= B_NO_LOW_RESOURCE) {
				// In low memory situations we bypass the cache beyond a
				// certain I/O size.
				function = doWrite ? write_to_file : read_from_file;
			} else
				function = doWrite ? write_to_cache : read_into_cache;

			if (doWrite && ref->write_throttled) {
				// Make sure there's enough space in the modified queue for the
				// next set of pages. The situation can change while we have locks
				// released, but since the modified quota is "best effort" anyway
				// as mapped pages may be modified at any time, that's acceptable.
				page_num_t toModified = 0;
				for (size_t i = 0; i < bytesLeft && i < (B_PAGE_SIZE * MAX_IO_VECS);
						i += B_PAGE_SIZE) {
					vm_page* page = cache->LookupPage(offset + i);
					if (page == NULL || page->State() != PAGE_STATE_MODIFIED)
						toModified++;
				}

				// The wait unlocks the cache. Write the pages we found missing
				// so far first: a page fault through a mapping of the file
				// could insert a page among them meanwhile, and
				// write_to_cache() would then insert a second page at that
				// offset.
				status = satisfy_cache_io(ref, cookie, function, offset,
					buffer, useBuffer, pageOffset, bytesLeft, reservePages,
					lastOffset, lastBuffer, lastPageOffset, lastLeft,
					lastReservedPages, &reservation);
				if (status != B_OK)
					return partial(status);

				// Only a kill ends the wait early. Any other signal would
				// make the write fail with EINTR, or come back short, even
				// with SA_RESTART, or if the signal is ignored, and a signal
				// to the team interrupts all of its threads: but no one
				// expects that of a regular file (GNU ld takes a short write
				// for a full disk).
				// Without a buffer, this is a file system filling the new
				// part of a growing file with zeros: if a signal ended the
				// fill half way, the rest would show old disk contents. The
				// file system may hold a transaction the page writers need to
				// get under the quota (a removed file's pages go only once
				// its vnode is freed), so the fill waits at most a second,
				// then goes on over the quota.
				if (useBuffer || !fillOverQuota) {
					uint32 waitFlags = B_KILL_CAN_INTERRUPT;
					bigtime_t timeout = 0;
					if (!useBuffer) {
						waitFlags = B_KILL_CAN_INTERRUPT | B_RELATIVE_TIMEOUT;
						timeout = 1000000;
					}
					locker.Unlock();
					status = modifiedQueue->WaitIfOverQuota(toModified,
						timeout, waitFlags);
					locker.Lock();
					if (status == B_TIMED_OUT && !useBuffer) {
						fillOverQuota = true;
						status = B_OK;
					}
					if (status != B_OK)
						return partial(status);
				}
			}
		}

		// check if this page is already in memory
		vm_page* page = cache->LookupPage(offset);
		if (page != NULL) {
			// The page may be busy - since we need to unlock the cache sometime
			// in the near future, we need to satisfy the request of the pages
			// we didn't get yet (to make sure no one else interferes in the
			// meantime).
			status = satisfy_cache_io(ref, cookie, function, offset,
				buffer, useBuffer, pageOffset, bytesLeft, reservePages,
				lastOffset, lastBuffer, lastPageOffset, lastLeft,
				lastReservedPages, &reservation);
			if (status != B_OK)
				return partial(status);

			// Since satisfy_cache_io() unlocks the cache, we need to look up
			// the page again.
			page = cache->LookupPage(offset);
			if (page != NULL && page->busy) {
				cache->WaitForPageEvents(page, PAGE_EVENT_NOT_BUSY, true);
				continue;
			}
		}

		size_t bytesInPage = min_c(size_t(B_PAGE_SIZE - pageOffset), bytesLeft);

		TRACE(("lookup page from offset %lld: %p, size = %lu, pageOffset "
			"= %lu\n", offset, page, bytesLeft, pageOffset));

		if (page != NULL) {
			if (doWrite || useBuffer) {
				// Since the following user_mem{cpy,set}() might cause a page
				// fault, which in turn might cause pages to be reserved, we
				// need to unlock the cache temporarily to avoid a potential
				// deadlock. To make sure that our page doesn't go away, we mark
				// it busy for the time.
				page->busy = true;
				if (doWrite) {
					// Readers without the cache lock must not use the page
					// while we change it.
					cache->PageContentsChanging(page);
				}
				locker.Unlock();

				// copy the contents of the page already in memory
				phys_addr_t pageAddress
					= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE
						+ pageOffset;
				bool userBuffer = IS_USER_ADDRESS(buffer);
				if (doWrite) {
					if (useBuffer) {
						status = vm_memcpy_to_physical(pageAddress, (void*)buffer,
							bytesInPage, userBuffer);
					} else {
						vm_memset_physical(pageAddress, 0, bytesInPage);
					}
				} else if (useBuffer) {
					status = vm_memcpy_from_physical((void*)buffer, pageAddress,
						bytesInPage, userBuffer);
				}

				locker.Lock();

				if (doWrite) {
					DEBUG_PAGE_ACCESS_START(page);

					page->modified = true;

					if (page->State() != PAGE_STATE_MODIFIED)
						vm_page_set_state(page, PAGE_STATE_MODIFIED);

					DEBUG_PAGE_ACCESS_END(page);
				}

				cache->MarkPageUnbusy(page);
			}

			// If it is cached only, requeue the page, so the respective queue
			// roughly remains LRU first sorted.
			if (page->State() == PAGE_STATE_CACHED
					|| page->State() == PAGE_STATE_MODIFIED) {
				DEBUG_PAGE_ACCESS_START(page);
				vm_page_requeue(page, true, NULL);
				DEBUG_PAGE_ACCESS_END(page);
			}

			if (status != B_OK)
				return partial(status);

			if (bytesLeft <= bytesInPage) {
				// we've read the last page, so we're done!
				return B_OK;
			}

			// prepare a potential gap request
			lastBuffer = buffer + bytesInPage;
			lastLeft = bytesLeft - bytesInPage;
			lastOffset = offset + B_PAGE_SIZE;
			lastPageOffset = 0;
		}

		if ((lastOffset + (off_t)lastLeft) > cache->virtual_end) {
			// Someone else must've shrunk the cache.
			if (lastOffset > startOffset)
				*_size = lastOffset - startOffset;
			else
				*_size = 0;
			return B_OK;
		}

		if (bytesLeft <= bytesInPage)
			break;

		buffer += bytesInPage;
		bytesLeft -= bytesInPage;
		pageOffset = 0;
		offset += B_PAGE_SIZE;
		pagesProcessed++;

		if (buffer - lastBuffer + lastPageOffset >= kMaxChunkSize) {
			status = satisfy_cache_io(ref, cookie, function, offset,
				buffer, useBuffer, pageOffset, bytesLeft, reservePages,
				lastOffset, lastBuffer, lastPageOffset, lastLeft,
				lastReservedPages, &reservation);
			if (status != B_OK)
				return partial(status);
		}
	}

	// fill the last remaining bytes of the request (either write or read)

	status = function(ref, cookie, lastOffset, lastPageOffset, lastBuffer,
		lastLeft, useBuffer, &reservation, 0);
	if (status != B_OK)
		return partial(status);
	return B_OK;
}


/*!	Copies the file's pages from \a offset to \a buffer without locking the
	cache, for as long as they are in the cache and not busy. Returns the
	number of bytes copied; the caller has to read the rest the locked way.

	Reading the same file from many threads would otherwise serialize on the
	cache lock, which do_cache_io() takes at least twice per page.

	The page is looked up without the lock (VMCache::LookupPageUnlocked()),
	so it may be removed, reused, or changed while it is copied. The copy is
	only valid if the cache's pages sequence count did not change meanwhile:
	any such change bumps it. So that no stale data (possibly another file's
	or process') reaches the buffer even for a moment, the page is copied in
	chunks to the stack, each validated before it is copied to the buffer.
	The copy is taken from a page that is not busy, and a writer marks the
	page busy and bumps the sequence before it changes the page: a page is
	never seen half written, as with the locked path.

	The page is not requeued, which would need the cache lock. Instead, a
	cached page gets a non-zero usage count, which earns it another round
	in the cached queue before the page daemon frees it.
*/
static size_t
read_cached_unlocked(file_cache_ref* ref, off_t offset, addr_t buffer,
	size_t size)
{
	VMCache* cache = ref->cache;
	const bool userBuffer = IS_USER_ADDRESS(buffer);

	static const size_t kChunkSize = 512;
	uint8 chunk[kChunkSize] __attribute__((aligned(16)));

	size_t copied = 0;
	uint32 lastSequence = 1;
	vm_page* nextPage = NULL;
	while (copied < size) {
		const uint32 sequence = cache->PagesSequence();
		if ((sequence & 1) != 0)
			break;

		const off_t end = *(volatile off_t*)&cache->virtual_end;
		if (offset >= end)
			break;

		// The pages list links the pages in order: if nothing changed since
		// the previous page, the next one in the list may be the one we need.
		vm_page* page;
		if (sequence == lastSequence && nextPage != NULL
			&& nextPage->cache_offset == (page_num_t)(offset >> PAGE_SHIFT)) {
			page = nextPage;
		} else
			page = cache->LookupPageUnlocked(offset);
		if (page == NULL || page->busy)
			break;
		// see the contents of the page as of when it became unbusy
		memory_read_barrier();

		// validated with the copy below
		nextPage = *(vm_page* volatile*)&page->cache_next;

		const uint32 pageOffset = offset & (B_PAGE_SIZE - 1);
		size_t bytes = min_c(B_PAGE_SIZE - pageOffset, size - copied);
		if (offset + (off_t)bytes > end)
			bytes = end - offset;

		const phys_addr_t pageAddress
			= (phys_addr_t)page->physical_page_number * B_PAGE_SIZE + pageOffset;

		size_t done = 0;
		while (done < bytes) {
			const size_t chunkSize = min_c(kChunkSize, bytes - done);
			if (vm_memcpy_from_physical(chunk, pageAddress + done, chunkSize,
					false) != B_OK
				|| cache->PagesChangedSince(sequence)) {
				break;
			}

			void* target = (void*)(buffer + copied + done);
			if (userBuffer) {
				if (user_memcpy(target, chunk, chunkSize) != B_OK)
					break;
			} else
				memcpy(target, chunk, chunkSize);

			done += chunkSize;
		}
		if (done < bytes) {
			// The partially copied page is copied again the locked way.
			break;
		}

		if (page->usage_count == 0 && page->State() == PAGE_STATE_CACHED)
			page->usage_count = 1;

		lastSequence = sequence;

		copied += bytes;
		offset += bytes;
	}

	return copied;
}


static status_t
cache_io(void* ref, void* cookie, off_t offset, addr_t buffer,
	size_t* _size, bool doWrite)
{
	// Try to read the pages without locking the cache first.
	size_t copied = 0;
	if (!doWrite && buffer != 0) {
		copied = read_cached_unlocked((file_cache_ref*)ref, offset, buffer,
			*_size);
		if (copied == *_size)
			return B_OK;

		offset += copied;
		buffer += copied;
		*_size -= copied;
	}

	// What was copied without the lock counts, even if the rest fails.
	auto done = [&](status_t status) -> status_t {
		if (copied == 0)
			return status;
		if (status != B_OK)
			*_size = 0;
		*_size += copied;
		return B_OK;
	};

	const size_t originalSize = *_size;

	thread_get_current_thread()->page_fault_waits_allowed--;
	status_t status = do_cache_io(ref, cookie, offset, buffer, _size, doWrite);
	thread_get_current_thread()->page_fault_waits_allowed++;

	if (buffer != 0 && (status == B_BUSY || status == B_BAD_ADDRESS)) {
		// This likely (B_BUSY) means, or could (B_BAD_ADDRESS) mean, that the
		// fault handler would've needed to wait for a page, but we can't allow
		// that here because it could be one of our pages that it would've
		// waited on, which would cause a deadlock. So, we temporarily lock
		// the memory before retrying.
		off_t retryOffset = offset;
		addr_t retryBuffer = buffer;
		size_t retrySize = originalSize;
		if (*_size != originalSize) {
			retryOffset += *_size;
			retryBuffer += *_size;
			retrySize -= *_size;
		} else {
			*_size = 0;
		}

		// Lock and retry one chunk at a time, the same size do_cache_io()
		// works in: wired pages can't be paged out, so wiring all of a large
		// request at once could take every free page and leave us waiting
		// for one that never comes.
		const uint32 lockFlags = doWrite ? 0 : B_READ_DEVICE;
		const size_t kMaxRetryChunk = MAX_IO_VECS * B_PAGE_SIZE;

		status = B_OK;
		while (retrySize > 0) {
			const size_t lockSize = min_c(retrySize, kMaxRetryChunk);
			status = lock_memory((void*)retryBuffer, lockSize, lockFlags);
			if (status != B_OK) {
				if (status != B_NO_MEMORY) {
					// The buffer cannot be used (e.g. it is read-only, and we
					// are reading). Report that like any other bad buffer.
					status = B_BAD_ADDRESS;
				}
				break;
			}

			size_t chunkDone = lockSize;
			thread_get_current_thread()->page_fault_waits_allowed--;
			status = do_cache_io(ref, cookie, retryOffset, retryBuffer, &chunkDone,
				doWrite);
			thread_get_current_thread()->page_fault_waits_allowed++;

			unlock_memory((void*)retryBuffer, lockSize, lockFlags);

			if (status != B_OK && chunkDone == lockSize) {
				// do_cache_io() leaves the size alone when it made no progress
				chunkDone = 0;
			}

			*_size += chunkDone;
			retryOffset += chunkDone;
			retryBuffer += chunkDone;
			retrySize -= chunkDone;

			// stop on an error or a short transfer (end of file)
			if (status != B_OK || chunkDone < lockSize)
				break;
		}

		if (status != B_OK && *_size != 0)
			return done(B_OK);
	}

	return done(status);
}


static status_t
file_cache_control(const char* subsystem, uint32 function, void* buffer,
	size_t bufferSize)
{
	switch (function) {
		case CACHE_CLEAR:
			// ToDo: clear the cache
			dprintf("cache_control: clear cache!\n");
			return B_OK;

		case CACHE_SET_MODULE:
		{
			cache_module_info* module = sCacheModule;

			// unset previous module

			if (sCacheModule != NULL) {
				sCacheModule = NULL;
				snooze(100000);	// 0.1 secs
				put_module(module->info.name);
			}

			// get new module, if any

			if (buffer == NULL)
				return B_OK;

			char name[B_FILE_NAME_LENGTH];
			if (!IS_USER_ADDRESS(buffer)
				|| user_strlcpy(name, (char*)buffer,
						B_FILE_NAME_LENGTH) < B_OK)
				return B_BAD_ADDRESS;

			if (strncmp(name, CACHE_MODULES_NAME, strlen(CACHE_MODULES_NAME)))
				return B_BAD_VALUE;

			dprintf("cache_control: set module %s!\n", name);

			status_t status = get_module(name, (module_info**)&module);
			if (status == B_OK)
				sCacheModule = module;

			return status;
		}
	}

	return B_BAD_HANDLER;
}


//	#pragma mark - private kernel API


void
file_cache_read_ahead(VMCache* cache, off_t offset, page_num_t pageCount)
{
	if (cache->type != CACHE_TYPE_VNODE || pageCount == 0)
		return;

	cache->Lock();

	file_cache_ref* ref = ((VMVnodeCache*)cache)->FileCacheRef();
	const off_t end = min_c(offset + (off_t)pageCount * B_PAGE_SIZE,
		PAGE_ALIGN(cache->virtual_end));
	if (ref == NULL || offset >= end) {
		cache->Unlock();
		return;
	}

	// read up to the first page the cache already has
	off_t readEnd = end;
	VMCachePagesTree::Iterator it = cache->pages.GetIterator(
		offset >> PAGE_SHIFT, true, true);
	if (vm_page* page = it.Next()) {
		if ((off_t)page->cache_offset << PAGE_SHIFT < readEnd)
			readEnd = (off_t)page->cache_offset << PAGE_SHIFT;
	}
	if (readEnd <= offset) {
		cache->Unlock();
		return;
	}
	const generic_size_t size = readEnd - offset;

	// it's a hint: don't wait for pages
	vm_page_reservation reservation;
	if (!vm_page_try_reserve_pages(&reservation, size / B_PAGE_SIZE,
			VM_PRIORITY_USER)) {
		cache->Unlock();
		return;
	}

	PrecacheIO* io = new(std::nothrow) PrecacheIO(ref, offset, size);
	if (io == NULL || io->Prepare(&reservation) != B_OK) {
		// PrecacheIO::Prepare() fails before it inserts any page
		cache->Unlock();
		delete io;
		vm_page_unreserve_pages(&reservation);
		return;
	}

	// we must not have the cache locked during I/O
	cache->Unlock();
	vm_page_unreserve_pages(&reservation);

	io->ReadAsync();
}


extern "C" void
cache_prefetch_vnode(struct vnode* vnode, off_t offset, size_t size)
{
	if (size == 0)
		return;

	VMCache* cache;
	if (vfs_get_vnode_cache(vnode, &cache, false) != B_OK)
		return;
	if (cache->type != CACHE_TYPE_VNODE) {
		cache->ReleaseRef();
		return;
	}

	file_cache_ref* ref = ((VMVnodeCache*)cache)->FileCacheRef();
	off_t fileSize = cache->virtual_end;

	if ((off_t)(offset + size) > fileSize)
		size = fileSize - offset;

	// "offset" and "size" are always aligned to B_PAGE_SIZE,
	offset = ROUNDDOWN(offset, B_PAGE_SIZE);
	size = ROUNDUP(size, B_PAGE_SIZE);

	const size_t pagesCount = size / B_PAGE_SIZE;

	// Don't do anything if we don't have the resources left, or the cache
	// already contains more than 2/3 of its pages
	if (offset >= fileSize || vm_page_num_unused_pages() < 2 * pagesCount
		|| (3 * cache->page_count) > (2 * fileSize / B_PAGE_SIZE)) {
		cache->ReleaseRef();
		return;
	}

	size_t bytesToRead = 0;
	off_t lastOffset = offset;

	vm_page_reservation reservation;
	vm_page_reserve_pages(&reservation, pagesCount, VM_PRIORITY_USER);

	cache->Lock();

	while (true) {
		// check if this page is already in memory
		if (size > 0) {
			vm_page* page = cache->LookupPage(offset);

			offset += B_PAGE_SIZE;
			size -= B_PAGE_SIZE;

			if (page == NULL) {
				bytesToRead += B_PAGE_SIZE;
				continue;
			}
		}
		if (bytesToRead != 0) {
			// read the part before the current page (or the end of the request)
			PrecacheIO* io = new(std::nothrow) PrecacheIO(ref, lastOffset,
				bytesToRead);
			if (io == NULL || io->Prepare(&reservation) != B_OK) {
				cache->Unlock();
				delete io;
				cache->Lock();
				break;
			}

			// we must not have the cache locked during I/O
			cache->Unlock();
			io->ReadAsync();
			cache->Lock();

			bytesToRead = 0;
		}

		if (size == 0) {
			// we have reached the end of the request
			break;
		}

		lastOffset = offset;
	}

	cache->ReleaseRefAndUnlock();
	vm_page_unreserve_pages(&reservation);
}


extern "C" void
cache_prefetch(dev_t mountID, ino_t vnodeID, off_t offset, size_t size)
{
	// ToDo: schedule prefetch

	TRACE(("cache_prefetch(vnode %ld:%lld)\n", mountID, vnodeID));

	// get the vnode for the object, this also grabs a ref to it
	struct vnode* vnode;
	if (vfs_get_vnode(mountID, vnodeID, true, &vnode) != B_OK)
		return;

	cache_prefetch_vnode(vnode, offset, size);
	vfs_put_vnode(vnode);
}


extern "C" void
cache_node_opened(struct vnode* vnode, VMCache* cache,
	dev_t mountID, ino_t parentID, ino_t vnodeID, const char* name)
{
	if (sCacheModule == NULL || sCacheModule->node_opened == NULL)
		return;

	off_t size = -1;
	if (cache != NULL && cache->type == CACHE_TYPE_VNODE) {
		file_cache_ref* ref = ((VMVnodeCache*)cache)->FileCacheRef();
		if (ref != NULL)
			size = cache->virtual_end;
	}

	sCacheModule->node_opened(vnode, mountID, parentID, vnodeID, name,
		size);
}


extern "C" void
cache_node_closed(struct vnode* vnode, VMCache* cache,
	dev_t mountID, ino_t vnodeID)
{
	if (sCacheModule == NULL || sCacheModule->node_closed == NULL)
		return;

	int32 accessType = 0;
	if (cache != NULL && cache->type == CACHE_TYPE_VNODE) {
		// ToDo: set accessType
	}

	sCacheModule->node_closed(vnode, mountID, vnodeID, accessType);
}


extern "C" void
cache_node_launched(size_t argCount, char*  const* args)
{
	if (sCacheModule == NULL || sCacheModule->node_launched == NULL)
		return;

	sCacheModule->node_launched(argCount, args);
}


extern "C" status_t
file_cache_init_post_boot_device(void)
{
	// A cache module (as file_cache/launch_speedup/v1, which no image
	// includes) is only looked for when the kernel settings name one, with
	// "file_cache_module <name>"
	void* handle = load_driver_settings("kernel");
	if (handle == NULL)
		return B_OK;

	// Like CACHE_SET_MODULE, only accept a cache module: any other module
	// would be called through the cache hooks
	const char* name = get_driver_parameter(handle, "file_cache_module", NULL,
		NULL);
	if (name != NULL) {
		if (strncmp(name, CACHE_MODULES_NAME, strlen(CACHE_MODULES_NAME)) != 0)
			dprintf("file_cache: %s is not a cache module\n", name);
		else if (get_module(name, (module_info**)&sCacheModule) == B_OK)
			dprintf("file_cache: using cache module %s\n", name);
	}

	unload_driver_settings(handle);
	return B_OK;
}


extern "C" status_t
file_cache_init(void)
{
	// allocate a clean page we can use for writing zeroes
	vm_page_reservation reservation;
	vm_page_reserve_pages(&reservation, 1, VM_PRIORITY_SYSTEM);
	vm_page* page = vm_page_allocate_page(&reservation,
		PAGE_STATE_WIRED | VM_PAGE_ALLOC_CLEAR);
	vm_page_unreserve_pages(&reservation);

	sZeroPage = (phys_addr_t)page->physical_page_number * B_PAGE_SIZE;

	for (uint32 i = 0; i < kZeroVecCount; i++) {
		sZeroVecs[i].base = sZeroPage;
		sZeroVecs[i].length = B_PAGE_SIZE;
	}

	register_generic_syscall(CACHE_SYSCALLS, file_cache_control, 1, 0);
	return B_OK;
}


//	#pragma mark - public FS API


extern "C" void*
file_cache_create(dev_t mountID, ino_t vnodeID, off_t size)
{
	TRACE(("file_cache_create(mountID = %ld, vnodeID = %lld, size = %lld)\n",
		mountID, vnodeID, size));

	file_cache_ref* ref = new file_cache_ref;
	if (ref == NULL)
		return NULL;

	memset(ref->last_access, 0, sizeof(ref->last_access));
	ref->last_access_index = 0;
	ref->disabled_count = 0;
	ref->write_throttled = true;
	ref->unwritten_start = 0;
	ref->unwritten_end = 0;
	ref->unwritten_generation = 0;
	ref->uncached_reads_done.Init(ref, "file cache uncached reads");

	// TODO: delay VMCache creation until data is
	//	requested/written for the first time? Listing lots of
	//	files in Tracker (and elsewhere) could be slowed down.
	//	Since the file_cache_ref itself doesn't have a lock,
	//	we would need to "rent" one during construction, possibly
	//	the vnode lock, maybe a dedicated one.
	//	As there shouldn't be too much contention, we could also
	//	use atomic_test_and_set(), and free the resources again
	//	when that fails...

	// Get the vnode for the object
	// (note, this does not grab a reference to the node)
	if (vfs_lookup_vnode(mountID, vnodeID, &ref->vnode) != B_OK)
		goto err1;

	// Gets (usually creates) the cache for the node
	if (vfs_get_vnode_cache(ref->vnode, &ref->cache, true) != B_OK)
		goto err1;

	ref->cache->virtual_end = size;
	((VMVnodeCache*)ref->cache)->SetFileCacheRef(ref);
	return ref;

err1:
	delete ref;
	return NULL;
}


extern "C" void
file_cache_delete(void* _cacheRef)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	if (ref == NULL)
		return;

	TRACE(("file_cache_delete(ref = %p)\n", ref));

	ref->cache->ReleaseRef();
	delete ref;
}


extern "C" void
file_cache_enable(void* _cacheRef)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	AutoLocker<VMCache> _(ref->cache);

	if (ref->disabled_count == 0) {
		panic("Unbalanced file_cache_enable()!");
		return;
	}

	ref->disabled_count--;
}


extern "C" status_t
file_cache_disable(void* _cacheRef)
{
	// TODO: This function only removes all pages from the cache and prevents
	// that the file cache functions add any new ones until re-enabled. The
	// VM (on page fault) can still add pages, if the file is mmap()ed. We
	// should mark the cache to prevent shared mappings of the file and fix
	// the page fault code to deal correctly with private mappings (i.e. only
	// insert pages in consumer caches).

	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	AutoLocker<VMCache> _(ref->cache);

	// If already disabled, there's nothing for us to do.
	if (ref->disabled_count > 0) {
		ref->disabled_count++;
		return B_OK;
	}

	// The file cache is not yet disabled. We need to evict all cached pages.
	status_t error = ref->cache->FlushAndRemoveAllPages();
	if (error != B_OK)
		return error;

	ref->disabled_count++;
	return B_OK;
}


extern "C" bool
file_cache_is_enabled(void* _cacheRef)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	AutoLocker<VMCache> _(ref->cache);

	return ref->disabled_count == 0;
}


extern "C" status_t
file_cache_set_size(void* _cacheRef, off_t newSize)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	TRACE(("file_cache_set_size(ref = %p, size = %lld)\n", ref, newSize));

	if (ref == NULL)
		return B_OK;

	VMCache* cache = ref->cache;
	AutoLocker<VMCache> _(cache);

	status_t status = cache->Resize(newSize, VM_PRIORITY_USER);
		// Note, the priority doesn't really matter, since this cache doesn't
		// reserve any memory.
	if (status == B_OK && ref->unwritten_end > newSize)
		ref->unwritten_end = newSize;
	return status;
}


/*!	Like file_cache_set_size(), but if the file grows, the file's new part
	is not filled yet: its blocks may still hold anything. Until the file
	system calls file_cache_clear_unwritten(), whatever the cache reads from
	that range is replaced by zeros before anyone can see it.

	The range is marked before the new size becomes visible, so no reader can
	slip in. The file system has to fill the range (through the file cache,
	for example with file_cache_write() and a NULL buffer), and it has to
	keep other writers out of the range until it is filled and cleared:
	pages the cache read there would hold zeros, and the cache could evict
	clean ones. Only one range is tracked: a second growth before the first
	range is cleared extends it if it starts where the first one ends, and
	replaces it otherwise.
*/
extern "C" status_t
file_cache_set_size_unwritten(void* _cacheRef, off_t newSize)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	if (ref == NULL)
		return B_OK;

	VMCache* cache = ref->cache;
	AutoLocker<VMCache> _(cache);

	const off_t oldSize = cache->virtual_end;
	if (newSize > oldSize) {
		// The range ends at the old size, if there is one: a truncation
		// clips it. Extend it only if this growth continues it; else the
		// file's data between the two would read as zeros.
		if (!ref->HasUnwritten() || ref->unwritten_end != oldSize)
			ref->unwritten_start = oldSize;
		ref->unwritten_end = newSize;
		ref->unwritten_generation++;
	}

	status_t status = cache->Resize(newSize, VM_PRIORITY_USER);
	if (status != B_OK) {
		if (newSize > oldSize)
			ref->unwritten_end = oldSize;
		return status;
	}

	if (ref->unwritten_end > newSize)
		ref->unwritten_end = newSize;
	return B_OK;
}


/*!	Sets whether file_cache_write() waits until the device has few enough
	modified pages before it adds to them (the default), or never does.

	The wait is for the page writer, which needs what the file system's
	write hooks need for every file it writes back: in most file systems a
	lock of the node. A file system that calls file_cache_write() with such
	a lock held, of any node that may have modified pages, cannot wait: the
	page writer would wait for the lock in turn, and neither would get
	anywhere. If it cannot avoid that for some of its files (those it writes
	in a transaction that has locked other nodes, say), it turns the wait
	off for them. Their writes are then not held back when the device cannot
	keep up, so this is for files that are written rarely, or in small
	amounts.
*/
extern "C" void
file_cache_set_write_throttled(void* _cacheRef, bool throttled)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	if (ref == NULL)
		return;

	AutoLocker<VMCache> _(ref->cache);
	ref->write_throttled = throttled;
}


/*!	Ends what file_cache_set_size_unwritten() started: the file system has
	filled the file's new part, or, if that failed, gives up on it.
*/
extern "C" void
file_cache_clear_unwritten(void* _cacheRef)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	if (ref == NULL)
		return;

	AutoLocker<VMCache> locker(ref->cache);

	// Reads that started before the range was marked may have read its
	// blocks unfilled, without knowing of the range yet: let them finish,
	// and see it.
	while (has_older_uncached_reads(ref)) {
		ConditionVariableEntry entry;
		ref->uncached_reads_done.Add(&entry);
		locker.Unlock();
		entry.Wait();
		locker.Lock();
	}

	ref->unwritten_start = ref->unwritten_end = 0;
}


/*!	Registers a read of the file that doesn't go through the file cache, like
	a page fault's (see begin_uncached_read()). The cache must be locked.
*/
void
file_cache_begin_uncached_read(file_cache_ref* ref,
	file_cache_uncached_read* read)
{
	begin_uncached_read(ref, read);
}


/*!	Ends a read registered with file_cache_begin_uncached_read(), and
	replaces with zeros what \a vecs, which hold the file's data from
	\a offset on, read from the file's unwritten range. \a vecs may be
	\c NULL, if the read failed. The cache must be locked.
*/
void
file_cache_end_uncached_read(file_cache_ref* ref,
	file_cache_uncached_read* read, off_t offset, const generic_io_vec* vecs,
	size_t count, bool physical)
{
	off_t startBefore, endBefore;
	end_uncached_read(ref, read, startBefore, endBefore);
	if (vecs == NULL)
		return;

	zero_range(startBefore, endBefore, offset, vecs, count, physical);
	zero_range(read->unwritten_start, read->unwritten_end, offset, vecs,
		count, physical);
}


// A detached busy page can still be on its way to the filesystem. A
// subsequent extension could make that old write fall inside the file
// again. Opt in only when page callbacks can run while the caller waits.
extern "C" status_t
file_cache_set_size_wait(void* _cacheRef, off_t newSize)
{
	if (_cacheRef == NULL || newSize < 0)
		return B_BAD_VALUE;

	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	VMCache* cache = ref->cache;
	AutoLocker<VMCache> locker(cache);
	if (newSize < cache->virtual_end) {
		// Include the page straddling EOF. Keep the cache locked from the
		// last scan through Resize() so no new write can start in between.
		page_num_t first = newSize >> PAGE_SHIFT;
		VMCachePagesTree::Iterator it = cache->pages.GetIterator(first, true, true);
		while (vm_page* page = it.Next()) {
			if (page->busy) {
				cache->WaitForPageEvents(page, PAGE_EVENT_NOT_BUSY, true);
				it = cache->pages.GetIterator(first, true, true);
			}
		}
	}
	status_t status = cache->Resize(newSize, VM_PRIORITY_USER);
	// as file_cache_set_size(): a truncation clips the unwritten range
	if (status == B_OK && ref->unwritten_end > newSize)
		ref->unwritten_end = newSize;
	return status;
}


extern "C" status_t
file_cache_sync(void* _cacheRef)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;
	if (ref == NULL)
		return B_BAD_VALUE;

	return ref->cache->WriteModified();
}


extern "C" status_t
file_cache_read(void* _cacheRef, void* cookie, off_t offset, void* buffer,
	size_t* _size)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	TRACE(("file_cache_read(ref = %p, offset = %lld, buffer = %p, size = %lu)\n",
		ref, offset, buffer, *_size));

	// Bounds checking. We do this here so it applies to uncached I/O.
	if (offset < 0)
		return B_BAD_VALUE;
	const off_t fileSize = ref->cache->virtual_end;
	if (offset >= fileSize || *_size == 0) {
		*_size = 0;
		return B_OK;
	}
	if ((off_t)(offset + *_size) > fileSize)
		*_size = fileSize - offset;

	if (ref->disabled_count > 0) {
		// Caching is disabled -- read directly from the file.
		generic_size_t size = *_size;
		status_t error = read_uncached(ref, cookie, offset, (addr_t)buffer,
			&size);
		*_size = size;
		return error;
	}

	return cache_io(ref, cookie, offset, (addr_t)buffer, _size, false);
}


extern "C" status_t
file_cache_write(void* _cacheRef, void* cookie, off_t offset,
	const void* buffer, size_t* _size)
{
	file_cache_ref* ref = (file_cache_ref*)_cacheRef;

	// We don't do bounds checking here, as we are relying on the
	// file system which called us to already have done that and made
	// adjustments as necessary, unlike in read().

	// cache_io() needs something to transfer.
	if (*_size == 0)
		return B_OK;

	if (ref->disabled_count > 0) {
		// Caching is disabled -- write directly to the file.
		if (buffer != NULL) {
			generic_io_vec vec;
			vec.base = (addr_t)buffer;
			generic_size_t size = vec.length = *_size;

			status_t error = vfs_write_pages(ref->vnode, cookie, offset, &vec,
				1, 0, &size);
			*_size = size;
			return error;
		}
		return write_zeros_to_file(ref->vnode, cookie, offset, _size);
	}

	status_t status = cache_io(ref, cookie, offset,
		(addr_t)const_cast<void*>(buffer), _size, true);

	TRACE(("file_cache_write(ref = %p, offset = %lld, buffer = %p, size = %lu)"
		" = %ld\n", ref, offset, buffer, *_size, status));

	return status;
}

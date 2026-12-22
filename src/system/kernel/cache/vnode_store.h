/*
 * Copyright 2008-2016, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2004-2007, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef VNODE_STORE_H
#define VNODE_STORE_H


#include <vm/VMCache.h>
#include <Referenceable.h>
#include <util/DoublyLinkedList.h>


struct file_cache_ref;
struct generic_io_vec;

/*!	A read of a file that doesn't go through a busy page of its file cache,
	in flight. See file_cache_begin_uncached_read().
*/
struct file_cache_uncached_read
	: DoublyLinkedListLinkImpl<file_cache_uncached_read> {
	int32	generation;
	off_t	unwritten_start;
	off_t	unwritten_end;
};

void file_cache_begin_uncached_read(file_cache_ref* ref,
	file_cache_uncached_read* read);
void file_cache_end_uncached_read(file_cache_ref* ref,
	file_cache_uncached_read* read, off_t offset, const generic_io_vec* vecs,
	size_t count, bool physical);


/*!	Starts reading the pages of \a cache from \a offset on, at most
	\a pageCount of them and up to the first page the cache already has or the
	end of the file, into the cache in the background. Gives up when the pages
	aren't readily available. Must be called without any locks held.
*/
void file_cache_read_ahead(VMCache* cache, off_t offset, page_num_t pageCount);


/*!	How page faults read ahead in a file (see fault_read_ahead_window() in
	vm.cpp). Protected by the cache's lock.
*/
struct fault_read_ahead_state {
	page_num_t	start;		// first page of the last read-ahead window
	page_num_t	end;		// first page after it
	page_num_t	marker;		// a fault on this page reads the next window
	uint32		window;		// size of the last window in pages, 0 for none
	uint32		misses;		// read-arounds without later hits
};


class VMVnodeCache final : public VMCache {
public:
			status_t			Init(struct vnode* vnode,
									ModifiedPageQueue* modifiedQueue,
									uint32 allocationFlags);
								VMVnodeCache();
	virtual						~VMVnodeCache();

	virtual	status_t			Commit(off_t size, int priority);
	virtual	bool				StoreHasPage(off_t offset);

	virtual	status_t			Read(off_t offset, const generic_io_vec* vecs,
									size_t count, uint32 flags,
									generic_size_t* _numBytes);
	virtual	status_t			Write(off_t offset, const generic_io_vec* vecs,
									size_t count, uint32 flags,
									generic_size_t* _numBytes);
	virtual	status_t			WriteAsync(off_t offset,
									const generic_io_vec* vecs, size_t count,
									generic_size_t numBytes, uint32 flags,
									AsyncIOCallback* callback);
	virtual	bool				CanWritePage(off_t offset);
	virtual	ModifiedPageQueue*	ModifiedQueue();

	virtual	status_t			Fault(struct VMAddressSpace* aspace,
									off_t offset);

	virtual	status_t			AcquireUnreferencedStoreRef();
	virtual	void				AcquireStoreRef();
	virtual	void				ReleaseStoreRef();

	virtual	void				Dump(bool showPages) const;

			void				SetFileCacheRef(file_cache_ref* ref)
									{ fFileCacheRef = ref; }
			file_cache_ref*		FileCacheRef() const
									{ return fFileCacheRef; }

			void				VnodeDeleted()	{ fVnodeDeleted = true; }

			fault_read_ahead_state& FaultReadAhead()
									{ return fFaultReadAhead; }

			dev_t				DeviceId() const
									{ return fDevice; }
			ino_t				InodeId() const
									{ return fInode; }

protected:
	virtual	void				DeleteObject();

private:
			struct vnode*		fVnode;
			file_cache_ref*		fFileCacheRef;
			ino_t				fInode;
			dev_t				fDevice;
	BReference<ModifiedPageQueue> fModifiedPageQueue;
	volatile bool				fVnodeDeleted;
			fault_read_ahead_state fFaultReadAhead;
};


#endif	/* VNODE_STORE_H */

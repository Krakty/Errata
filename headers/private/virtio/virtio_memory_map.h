/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _VIRTIO_MEMORY_MAP_H
#define _VIRTIO_MEMORY_MAP_H


#include <KernelExport.h>

#include <vm/vm.h>
#include <vm/vm_priv.h>
#include <vm/VMAddressSpace.h>
#include <vm/VMTranslationMap.h>


/*!	Like get_memory_map_etc(), for memory that is known to stay mapped, like
	wired kernel memory, or a buffer locked with lock_memory_etc().

	get_memory_map_etc() holds the lock of the translation map while it walks
	the page tables, so concurrent I/O from many threads of one address space
	(or from anywhere into kernel memory) serializes on it. That lock only
	guards against page tables going away under the walk. They cannot while
	the pages being looked up stay mapped: the tables on the way to a mapped
	page are never empty. So this walks them without the lock.

	\a addressSpace must be referenced by the caller (or be the kernel's).
*/
static inline status_t
virtio_get_wired_memory_map(VMAddressSpace* addressSpace, const void* address,
	size_t length, physical_entry* entries, uint32* _count)
{
	VMTranslationMap* map = addressSpace->TranslationMap();
	const uint32 maxCount = *_count;
	uint32 count = 0;
	addr_t virtualAddress = (addr_t)address;

	while (length > 0) {
		const addr_t pageOffset = virtualAddress % B_PAGE_SIZE;
		phys_addr_t physicalAddress;
		uint32 flags;
		// QueryInterrupt() is made for interrupts being disabled: some
		// page mappers use per-CPU slots then.
		const cpu_status state = disable_interrupts();
		const status_t status = map->QueryInterrupt(virtualAddress - pageOffset,
			&physicalAddress, &flags);
		restore_interrupts(state);
		if (status != B_OK || (flags & PAGE_PRESENT) == 0) {
			*_count = count;
			return B_BAD_ADDRESS;
		}
		physicalAddress += pageOffset;

		const size_t size = min_c(length, B_PAGE_SIZE - pageOffset);
		if (count > 0 && entries[count - 1].address + entries[count - 1].size
				== physicalAddress) {
			entries[count - 1].size += size;
		} else {
			if (count == maxCount) {
				*_count = count;
				return B_BUFFER_OVERFLOW;
			}
			entries[count].address = physicalAddress;
			entries[count].size = size;
			count++;
		}

		virtualAddress += size;
		length -= size;
	}

	*_count = count;
	return B_OK;
}


#endif	// _VIRTIO_MEMORY_MAP_H

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	libroot's allocator: mimalloc (see the Jamfile), compiled as a single
	unit whose own symbols are all hidden, so that applications that bring
	their own copy of mimalloc cannot interpose its internals. This file maps
	the C library's allocation functions and libroot's heap hooks (start-up,
	thread exit, fork()) to it.
*/


// Declare everything libroot exports before the hidden region below, so that
// these declarations keep the default visibility.
#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#include <OS.h>

#include <errno_private.h>
#include <libroot_private.h>
#include <syscalls.h>
#include <tls.h>
#include <vm_defs.h>


#pragma GCC visibility push(hidden)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
	// mi_prim_tls_slot() addresses the slot as a constant offset to %fs
#include "src/static.c"
#pragma GCC diagnostic pop
#pragma GCC visibility pop


_Static_assert(MI_TLS_SLOT == TLS_MALLOC_SLOT,
	"mimalloc must keep the default heap in libroot's malloc TLS slot");


#define LIBROOT_ALIAS(name, target) \
	extern __typeof(target) name \
		__attribute__((alias(#target), copy(target), \
			visibility("default")))


/*!	mmap() for mimalloc's segments and arenas, without the symbol lookup
	that libroot's mmap() does to name the area.
*/
void*
__libroot_malloc_mmap(void* address, size_t length, int protection, int flags,
	int fd)
{
	(void)fd;

	uint32 addressSpec;
	if ((flags & MAP_FIXED) != 0)
		addressSpec = B_EXACT_ADDRESS;
	else if (address != NULL)
		addressSpec = B_BASE_ADDRESS;
	else
		addressSpec = B_RANDOMIZED_ANY_ADDRESS;

	uint32 areaProtection = 0;
	if ((protection & PROT_READ) != 0)
		areaProtection |= B_READ_AREA;
	if ((protection & PROT_WRITE) != 0)
		areaProtection |= B_WRITE_AREA;
	if ((flags & MAP_NORESERVE) != 0)
		areaProtection |= B_OVERCOMMITTING_AREA;

	area_id area = _kern_map_file("malloc area", &address, addressSpec,
		length, areaProtection, REGION_PRIVATE_MAP, true, -1, 0);
	if (area < 0) {
		__set_errno(area);
		return MAP_FAILED;
	}

	return address;
}


// #pragma mark - C library


LIBROOT_ALIAS(malloc, mi_malloc);
LIBROOT_ALIAS(calloc, mi_calloc);
LIBROOT_ALIAS(realloc, mi_realloc);
LIBROOT_ALIAS(free, mi_free);
LIBROOT_ALIAS(memalign, mi_memalign);
LIBROOT_ALIAS(valloc, mi_valloc);
LIBROOT_ALIAS(posix_memalign, mi_posix_memalign);
LIBROOT_ALIAS(aligned_alloc, mi_aligned_alloc);


__attribute__((visibility("default"))) size_t
malloc_usable_size(void* pointer)
{
	return mi_usable_size(pointer);
}


// #pragma mark - libroot hooks


status_t
__init_heap(void)
{
	_mi_auto_process_init();
	return B_OK;
}


void
__heap_thread_init(void)
{
	// mimalloc sets up a thread's heap on its first allocation
}


void
__heap_thread_exit(void)
{
	// Called after the thread's TLS destructors ran: its heap is no longer
	// needed. Pages that still have blocks are abandoned and taken over by
	// other threads.
	mi_thread_done();
}


void
__heap_terminate_after(void)
{
}


/*	fork() in a multi-threaded team: the few locks mimalloc takes (the
	abandoned segment lists, message output) must not be held by another
	thread at the moment of the fork, or the child could never take them.
	Everything else is lock-free; the child's thread keeps its heap (the
	thread pointer, and so mimalloc's thread ID, does not change).
*/
void
__heap_before_fork(void)
{
	mi_subproc_t* subproc = &mi_subproc_default;
	mi_lock_acquire(&out_buf_lock);
	mi_lock_acquire(&subproc->abandoned_os_visit_lock);
	mi_lock_acquire(&subproc->abandoned_os_lock);

	const size_t arenaCount = mi_atomic_load_acquire(&mi_arena_count);
	for (size_t i = 0; i < arenaCount; i++) {
		mi_arena_t* arena = mi_atomic_load_ptr_acquire(mi_arena_t,
			&mi_arenas[i]);
		if (arena != NULL)
			mi_lock_acquire(&arena->abandoned_visit_lock);
	}
}


static void
heap_after_fork(bool child)
{
	mi_subproc_t* subproc = &mi_subproc_default;

	const size_t arenaCount = mi_atomic_load_acquire(&mi_arena_count);
	for (size_t i = 0; i < arenaCount; i++) {
		mi_arena_t* arena = mi_atomic_load_ptr_acquire(mi_arena_t,
			&mi_arenas[i]);
		if (arena == NULL)
			continue;
		if (child)
			mi_lock_init(&arena->abandoned_visit_lock);
		else
			mi_lock_release(&arena->abandoned_visit_lock);
	}

	if (child) {
		mi_lock_init(&subproc->abandoned_os_lock);
		mi_lock_init(&subproc->abandoned_os_visit_lock);
		mi_lock_init(&out_buf_lock);
	} else {
		mi_lock_release(&subproc->abandoned_os_lock);
		mi_lock_release(&subproc->abandoned_os_visit_lock);
		mi_lock_release(&out_buf_lock);
	}
}


void
__heap_after_fork_child(void)
{
	heap_after_fork(true);
}


void
__heap_after_fork_parent(void)
{
	heap_after_fork(false);
}

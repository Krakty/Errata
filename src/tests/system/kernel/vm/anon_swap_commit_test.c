/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * anon_swap_commit_test: an overcommitting anonymous cache (MAP_NORESERVE,
 * as malloc uses) must stay committed for all of its pages, those in memory
 * and those in swap. When it held more pages than commitment,
 * VMAnonymousCache::Discard() (MADV_FREE) lowered the commitment below the
 * pages left, and KDEBUG kernels panicked with
 *   ASSERT FAILED (VMAnonymousCache.cpp): size >= (page_count * 4096)
 * in VMAnonymousCache::Commit(). The registrar's and Tracker's malloc hit
 * this after the system had been swapping. Each round runs two cases:
 *
 * cut: the area is filled and pushed out to swap by a memory hog. munmap()
 *   of a page in the middle cuts it in two, and VMCache::Adopt() moves the
 *   pages above the cut to a new cache, with their swap slots but (before
 *   the fix) only the resident pages' commitment. The upper half is faulted
 *   back in, which doesn't commit (the pages were committed when first
 *   touched), and given back with MADV_FREE.
 *
 * fresh: the lower half of the area is filled and pushed out to swap. Then
 *   the upper half is touched for the first time. VMAnonymousCache::Fault()
 *   didn't commit these pages: it compared the commitment with the resident
 *   pages only, and the swapped-out ones left room. Then the lower half is
 *   faulted back in, and the whole area is given back with MADV_FREE.
 *
 * usage: anon_swap_commit_test [rounds [area-MB [hog-MB]]]
 *   rounds defaults to 3, area-MB to 128. hog-MB defaults to the amount of
 *   physical memory. The system needs swap space for area-MB + hog-MB - RAM.
 *   If the hog never pushes the area out, the test reports SKIP.
 */

#include <OS.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>


static size_t sHogSize;


static size_t
resident_pages(area_id area)
{
	area_info info;
	if (get_area_info(area, &info) != B_OK)
		return 0;
	return info.ram_size / B_PAGE_SIZE;
}


static void
push_out(void)
{
	static area_id hogAreas[1024];
	int hogCount = 0;
	size_t hogDone = 0;
	while (hogDone < sHogSize && hogCount < 1024) {
		size_t chunk = sHogSize - hogDone;
		if (chunk > (256 << 20))
			chunk = 256 << 20;
		void* address = NULL;
		area_id hog = create_area("anon_swap_commit_test hog", &address,
			B_ANY_ADDRESS, chunk, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (hog < 0)
			break;
		for (size_t offset = 0; offset < chunk; offset += B_PAGE_SIZE)
			((volatile uint8_t*)address)[offset] = 1;
		hogDone += chunk;
		hogAreas[hogCount++] = hog;
	}
	while (hogCount > 0)
		delete_area(hogAreas[--hogCount]);
}


static uint8_t*
map_area(size_t size)
{
	uint8_t* area = (uint8_t*)mmap(NULL, size, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (area == MAP_FAILED) {
		printf("FAIL: mmap: %s\n", strerror(errno));
		exit(1);
	}
	return area;
}


static void
fill(uint8_t* area, size_t first, size_t count)
{
	for (size_t page = first; page < first + count; page++)
		((uint32_t*)(area + page * B_PAGE_SIZE))[0] = (uint32_t)page + 1;
}


static void
check(const char* what, uint8_t* area, size_t first, size_t count)
{
	for (size_t page = first; page < first + count; page++) {
		uint32_t value = ((volatile uint32_t*)(area + page * B_PAGE_SIZE))[0];
		if (value != (uint32_t)page + 1) {
			printf("FAIL: %s: page %zu holds %u\n", what, page, value);
			exit(1);
		}
	}
}


static void
give_back(const char* what, uint8_t* address, size_t size)
{
	if (madvise(address, size, MADV_FREE) != 0) {
		printf("FAIL: %s: madvise(MADV_FREE): %s\n", what, strerror(errno));
		exit(1);
	}
}


/*!	Returns whether most of the area was in swap. */
static int
test_cut(size_t pages)
{
	uint8_t* area = map_area(pages * B_PAGE_SIZE);
	area_id areaID = area_for(area);
	fill(area, 0, pages);
	push_out();
	size_t resident = resident_pages(areaID);

	// cut the area in two, so that the upper half moves to a new cache
	const size_t cutPage = pages / 2;
	if (munmap(area + cutPage * B_PAGE_SIZE, B_PAGE_SIZE) != 0) {
		printf("FAIL: cut: munmap: %s\n", strerror(errno));
		exit(1);
	}

	// fault the upper half back in from swap, check it, and give it back
	uint8_t* upper = area + (cutPage + 1) * B_PAGE_SIZE;
	const size_t upperPages = pages - cutPage - 1;
	check("cut", area, cutPage + 1, upperPages);
	give_back("cut", upper, upperPages * B_PAGE_SIZE);

	printf("  cut: %zu of %zu pages resident after the hog\n", resident,
		pages);
	munmap(area, cutPage * B_PAGE_SIZE);
	munmap(upper, upperPages * B_PAGE_SIZE);
	return resident < pages / 2;
}


/*!	Returns whether most of the lower half was in swap. */
static int
test_fresh(size_t pages)
{
	uint8_t* area = map_area(pages * B_PAGE_SIZE);
	area_id areaID = area_for(area);
	const size_t lowerPages = pages / 2;
	fill(area, 0, lowerPages);
	push_out();
	size_t resident = resident_pages(areaID);

	// touch the upper half for the first time, then fault the lower half
	// back in from swap
	fill(area, lowerPages, pages - lowerPages);
	check("fresh", area, 0, pages);
	give_back("fresh", area, pages * B_PAGE_SIZE);

	printf("  fresh: %zu of %zu pages resident after the hog\n", resident,
		lowerPages);
	munmap(area, pages * B_PAGE_SIZE);
	return resident < lowerPages / 2;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3;
	size_t areaSize = (size_t)(argc > 2 ? atoi(argv[2]) : 128) << 20;
	system_info systemInfo;
	get_system_info(&systemInfo);
	sHogSize = argc > 3 ? (size_t)atoi(argv[3]) << 20
		: (size_t)systemInfo.max_pages * B_PAGE_SIZE;
	const size_t pages = areaSize / B_PAGE_SIZE;

	printf("anon_swap_commit_test: %d rounds, area %zu MB, hog %zu MB\n",
		rounds, areaSize >> 20, sHogSize >> 20);

	int cutSwapped = 0, freshSwapped = 0;
	for (int round = 1; round <= rounds; round++) {
		printf("round %d\n", round);
		fflush(stdout);
		cutSwapped += test_cut(pages);
		fflush(stdout);
		freshSwapped += test_fresh(pages);
		fflush(stdout);
	}

	if (cutSwapped == 0 && freshSwapped == 0) {
		printf("SKIP: the hog never pushed the area out to swap\n");
		return 0;
	}
	printf("PASS: %d rounds; the area was in swap in %d cut and %d fresh "
		"cases; no panic\n", rounds, cutSwapped, freshSwapped);
	return 0;
}

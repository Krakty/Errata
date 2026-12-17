/*
 * Copyright 2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


//!	Test application that reproduces bug #4778.


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <syscalls.h>


// The test used to run until memory ran out and then enter the debugger. It
// is bounded now, so that it can run unattended: the eater stops after
// sEatLimit bytes, the creator after sRounds areas.
static size_t sEatLimit = 256 * 1024 * 1024;
static int sRounds = 300;
static int sCreated = 0;
static volatile bool sCreatorDone = false;


status_t
memory_eater(void*)
{
	size_t total = 0;

	while (!sCreatorDone && total < sEatLimit) {
		size_t size = rand() % 16384 + 8;
		if (malloc(size) == NULL) {
			printf("out of memory after having allocated %ld bytes\n", total);
			break;
		} else
			total += size;

		snooze(10);
	}

	printf("\nmemory eater: allocated %ld bytes\n", total);
	return B_OK;
}


status_t
area_creator(void*)
{
	for (; sCreated < sRounds; sCreated++) {
		status_t status = B_ERROR;
		uint32 addressSpec = B_ANY_ADDRESS;
		void* base;
		bool readOnly = false;//(rand() % 256) > 127;
		if (!readOnly) {
			// reserve 128 MB of space for the area
			base = (void*)0x60000000;
			status = _kern_reserve_address_range((addr_t*)&base, B_BASE_ADDRESS,
				128 * 1024 * 1024);
			addressSpec = status == B_OK ? B_EXACT_ADDRESS : B_BASE_ADDRESS;
		}

		area_id area = create_area(readOnly ? "read-only memory" : "r/w memory",
			&base, addressSpec, B_PAGE_SIZE * 4, B_NO_LOCK,
			B_READ_AREA | (readOnly ? 0 : B_WRITE_AREA));
		if (area < 0) {
			printf("create_area() failed after %d areas: %s (reservation: "
				"%s)\n", sCreated, strerror(area), strerror(status));
			break;
		}

		snooze(10000);
	}

	sCreatorDone = true;
	return B_OK;
}


/*!	Usage: reserved_areas_test [areas [eat-MB]]
	Creates <areas> areas (default 300), each in a newly reserved 128 MB
	range where one fits, while another thread allocates up to <eat-MB> MB
	(default 256).
*/
int
main(int argc, char** argv)
{
	if (argc > 1)
		sRounds = atoi(argv[1]);
	if (argc > 2)
		sEatLimit = (size_t)atoi(argv[2]) << 20;

	thread_id eater = spawn_thread(&memory_eater, "memory eater",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(eater);

	thread_id creator = spawn_thread(&area_creator, "area creator",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(creator);

	status_t result;
	wait_for_thread(creator, &result);
	wait_for_thread(eater, &result);

	bool ok = sCreated == sRounds;
	printf("%s: created %d of %d areas\n", ok ? "PASS" : "FAIL", sCreated,
		sRounds);
	return ok ? 0 : 1;
}

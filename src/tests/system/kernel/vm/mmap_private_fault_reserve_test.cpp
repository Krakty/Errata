/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Write faults on a private file mapping while the file's cache is evicted
	all the time.

	A write fault on a private mapping of a file page that isn't cached
	reads the page into the file's cache, restarts, and copies it into the
	area's own cache. When the page is evicted again before the restart
	finds it, the fault reads it once more. vm_soft_fault() reserved its
	pages once, for a single pass, and a few such restarts used them up:
	"ASSERT FAILED (vm_page.cpp): reservation->count > 0" in
	vm_page_allocate_page() on a KDEBUG kernel.

	Faulters write a byte of a page (without changing it), which gives them a
	private copy, then madvise(MADV_DONTNEED) it, so that the next write
	faults on the file's page again. Evicters open the file with O_NOCACHE,
	which removes all its pages from the file cache, and writers rewrite
	pages of the file, so the cache keeps changing.

	Usage: mmap_private_fault_reserve_test [seconds [faulters [evicters]]]
	Uses a file in /tmp.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>


static const size_t kPageSize = 4096;
static const uint32_t kPages = 64;

static char sPath[64];
static int sFd;
static uint8_t* sMapping;
static volatile bool sStop;
static volatile uint64_t sFaults;
static volatile uint64_t sEvictions;
static volatile uint64_t sWrites;


static uint32_t
next_random(uint64_t& state)
{
	state = state * 6364136223846793005ULL + 1442695040888963407ULL;
	return (uint32_t)(state >> 33);
}


static void*
faulter(void* data)
{
	uint64_t state = (uintptr_t)data;
	uint64_t faults = 0;
	while (!sStop) {
		uint32_t index = next_random(state) % kPages;
		volatile uint8_t* page = sMapping + (size_t)index * kPageSize;

		// write fault: copy the file's page into the area's cache
		__sync_fetch_and_add(page, 0);
		// drop the copy again, so the next write faults on the file's page
		madvise((void*)page, kPageSize, MADV_DONTNEED);
		faults++;
	}
	__sync_fetch_and_add(&sFaults, faults);
	return NULL;
}


static void*
evicter(void*)
{
	uint64_t evictions = 0;
	while (!sStop) {
		int fd = open(sPath, O_RDONLY | O_NOCACHE);
		if (fd >= 0)
			close(fd);
		evictions++;
	}
	__sync_fetch_and_add(&sEvictions, evictions);
	return NULL;
}


static void*
writer(void* data)
{
	uint64_t state = (uintptr_t)data;
	uint8_t buffer[kPageSize];
	uint64_t writes = 0;
	while (!sStop) {
		uint32_t index = next_random(state) % kPages;
		memset(buffer, (int)(index & 0xff), sizeof(buffer));
		if (pwrite(sFd, buffer, sizeof(buffer), (off_t)index * kPageSize)
				== (ssize_t)sizeof(buffer)) {
			writes++;
		}
		usleep(1000);
	}
	__sync_fetch_and_add(&sWrites, writes);
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	int faulters = argc > 2 ? atoi(argv[2]) : 8;
	int evicters = argc > 3 ? atoi(argv[3]) : 4;
	if (faulters < 1 || faulters > 64 || evicters < 1 || evicters > 64) {
		fprintf(stderr, "usage: %s [seconds [faulters [evicters]]]\n",
			argv[0]);
		return 2;
	}

	snprintf(sPath, sizeof(sPath), "/tmp/mmap_private_fault_reserve_%d",
		(int)getpid());
	sFd = open(sPath, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (sFd < 0) {
		fprintf(stderr, "open %s: %s\n", sPath, strerror(errno));
		return 1;
	}

	uint8_t buffer[kPageSize];
	for (uint32_t i = 0; i < kPages; i++) {
		memset(buffer, (int)(i & 0xff), sizeof(buffer));
		if (write(sFd, buffer, sizeof(buffer)) != (ssize_t)sizeof(buffer)) {
			fprintf(stderr, "write: %s\n", strerror(errno));
			return 1;
		}
	}
	fsync(sFd);

	sMapping = (uint8_t*)mmap(NULL, kPages * kPageSize,
		PROT_READ | PROT_WRITE, MAP_PRIVATE, sFd, 0);
	if (sMapping == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		return 1;
	}

	printf("mmap_private_fault_reserve_test: %d faulters, %d evicters, "
		"%d s\n", faulters, evicters, seconds);
	fflush(stdout);

	pthread_t threads[64 + 64 + 1];
	int count = 0;
	for (int i = 0; i < faulters; i++) {
		pthread_create(&threads[count++], NULL, faulter,
			(void*)(uintptr_t)(i + 1));
	}
	for (int i = 0; i < evicters; i++)
		pthread_create(&threads[count++], NULL, evicter, NULL);
	pthread_create(&threads[count++], NULL, writer, (void*)(uintptr_t)7);

	sleep(seconds);
	sStop = true;
	for (int i = 0; i < count; i++)
		pthread_join(threads[i], NULL);

	munmap(sMapping, kPages * kPageSize);
	close(sFd);
	unlink(sPath);

	printf("PASS: %llu faults, %llu evictions, %llu writes, no panic\n",
		(unsigned long long)sFaults, (unsigned long long)sEvictions,
		(unsigned long long)sWrites);
	return 0;
}

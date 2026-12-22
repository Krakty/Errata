/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that cached reads never return torn or foreign data while the
	file is concurrently written, truncated, extended and evicted.

	Every page of the file holds one 64 bit word, repeated: the page index
	in the upper half and a version in the lower half. Writers rewrite whole
	pages with a new version, a resizer shrinks the file and grows it again
	(which leaves zero pages behind), and an evicter opens the file with
	O_NOCACHE now and then, which removes all its pages from the file cache.
	Readers check that every page they read is either all zero or holds the
	same word throughout, with the right page index.

	Usage: file_cache_read_race_test [-r readers] [-w writers] [-s seconds]
		[-p pages] [-b pages per read] [-T|-G|-S|-O] [-E] [-U|-M] path

	-T enables the resizer, which shrinks the file and grows it again with
	ftruncate(); -G has it grow the file by writing its last page instead.
	Both let reads and writes race with the file growing, and BFS lets such
	a read see the old contents of the blocks it just allocated (a separate
	problem). -S shrinks the file while it is read, but grows it only while
	no one reads (it needs -w 0, since writes can grow the file too). -O
	truncates the file by opening it with O_TRUNC instead (with and without
	O_CREAT, by turns), and grows it again with ftruncate().
	-E enables the evicter.

	-U has the readers read through their own O_NOCACHE file descriptor,
	which disables the file's cache while it is open: all reads then go to
	the disk directly. -M has them read through a private mapping of the
	file instead: they write a page (without changing it), which gives them
	a private copy, then madvise(MADV_DONTNEED) it, which replaces the copy
	with the file's page, read from the disk if it isn't cached (use -E),
	and check it. Neither read has a busy page in the file's cache to hold
	off a truncation or the filling of the file's new part.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>


static const size_t kPageSize = 4096;
static const size_t kWords = kPageSize / sizeof(uint64_t);

static const char* sPath;
static int sFd;
static uint32_t sPages = 4096;
static uint32_t sPagesPerRead = 1;
static volatile int sStop;
static bool sGrowByWrite;
static bool sGrowExclusively;
static bool sTruncateOnOpen;
static bool sUncachedReads;
static bool sMappedReads;
static __thread sigjmp_buf* sFaultJump;
static pthread_rwlock_t sGrowLock = PTHREAD_RWLOCK_INITIALIZER;
static volatile uint64_t sReads;
static volatile uint64_t sShortReads;
static volatile uint64_t sZeroPages;
static volatile uint64_t sErrors;
static volatile uint64_t sWrites;
static volatile uint64_t sResizes;
static volatile uint64_t sEvictions;


static inline uint64_t
next_random(uint64_t& x)
{
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return x;
}


static void
fill_page(uint64_t* page, uint32_t index, uint32_t version)
{
	uint64_t word = ((uint64_t)index << 32) | version;
	for (size_t i = 0; i < kWords; i++)
		page[i] = word;
}


static bool
check_page(const uint64_t* page, uint32_t index)
{
	uint64_t word = page[0];
	if (word == 0) {
		for (size_t i = 1; i < kWords; i++) {
			if (page[i] != 0)
				return false;
		}
		__sync_fetch_and_add(&sZeroPages, 1);
		return true;
	}
	if ((uint32_t)(word >> 32) != index)
		return false;
	for (size_t i = 1; i < kWords; i++) {
		if (page[i] != word)
			return false;
	}
	return true;
}


static void*
reader(void* data)
{
	uint64_t x = (uintptr_t)data * 0x9e3779b97f4a7c15ULL + 1;
	size_t size = sPagesPerRead * kPageSize;
	uint64_t* buffer = (uint64_t*)malloc(size);

	int fd = sFd;
#ifdef O_NOCACHE
	if (sUncachedReads) {
		fd = open(sPath, O_RDONLY | O_NOCACHE);
		if (fd < 0) {
			fprintf(stderr, "open %s: %s\n", sPath, strerror(errno));
			__sync_fetch_and_add(&sErrors, 1);
			free(buffer);
			return NULL;
		}
	}
#endif

	while (!sStop) {
		uint32_t index = next_random(x) % (sPages - sPagesPerRead + 1);
		// poison the buffer, so that stale contents are noticed
		memset(buffer, 0xa5, size);
		if (sGrowExclusively)
			pthread_rwlock_rdlock(&sGrowLock);
		ssize_t bytes = pread(fd, buffer, size, (off_t)index * kPageSize);
		if (sGrowExclusively)
			pthread_rwlock_unlock(&sGrowLock);
		if (bytes < 0) {
			fprintf(stderr, "pread failed: %s\n", strerror(errno));
			__sync_fetch_and_add(&sErrors, 1);
			continue;
		}
		if ((size_t)bytes < size)
			__sync_fetch_and_add(&sShortReads, 1);
		if (bytes % kPageSize != 0) {
			fprintf(stderr, "pread returned %zd bytes\n", bytes);
			__sync_fetch_and_add(&sErrors, 1);
			continue;
		}
		for (uint32_t i = 0; i < bytes / kPageSize; i++) {
			const uint64_t* page = buffer + i * kWords;
			if (!check_page(page, index + i)) {
				if (__sync_fetch_and_add(&sErrors, 1) < 10) {
					size_t bad = 0;
					while (bad < kWords && page[bad] == page[0])
						bad++;
					fprintf(stderr, "page %u: word 0 %#llx, word %zu %#llx\n",
						index + i, (unsigned long long)page[0], bad,
						bad < kWords ? (unsigned long long)page[bad] : 0ULL);
				}
			}
		}
		__sync_fetch_and_add(&sReads, 1);
	}

	if (fd != sFd)
		close(fd);
	free(buffer);
	return NULL;
}


static void
handle_fault(int signal)
{
	if (sFaultJump != NULL)
		siglongjmp(*sFaultJump, 1);
	_exit(3);
}


/*!	Reads a page through a private mapping of the file, which is read from
	the file again for MADV_DONTNEED. Returns false if the page lies beyond
	the end of the file now.
*/
static bool
read_mapped_page(uint8_t* mapping, uint32_t index, uint64_t* buffer)
{
	volatile uint64_t* page = (volatile uint64_t*)(mapping
		+ (size_t)index * kPageSize);

	sigjmp_buf jump;
	if (sigsetjmp(jump, 1) != 0) {
		sFaultJump = NULL;
		madvise((void*)page, kPageSize, MADV_DONTNEED);
		return false;
	}
	sFaultJump = &jump;

	// Make a private copy of the page, without changing it, and let the
	// file's page replace it again: if the page isn't cached, that reads it
	// from the file.
	__sync_fetch_and_add(&page[0], 0);
	madvise((void*)page, kPageSize, MADV_DONTNEED);
	__sync_fetch_and_add(&page[0], 0);

	memcpy(buffer, (const void*)page, kPageSize);
	sFaultJump = NULL;

	// leave the page to the file again
	madvise((void*)page, kPageSize, MADV_DONTNEED);
	return true;
}


static void*
mapped_reader(void* data)
{
	uint64_t x = (uintptr_t)data * 0x9e3779b97f4a7c15ULL + 1;
	uint64_t* buffer = (uint64_t*)malloc(kPageSize);

	uint8_t* mapping = (uint8_t*)mmap(NULL, (size_t)sPages * kPageSize,
		PROT_READ | PROT_WRITE, MAP_PRIVATE, sFd, 0);
	if (mapping == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		__sync_fetch_and_add(&sErrors, 1);
		free(buffer);
		return NULL;
	}

	while (!sStop) {
		uint32_t index = next_random(x) % sPages;
		memset(buffer, 0xa5, kPageSize);
		if (!read_mapped_page(mapping, index, buffer)) {
			__sync_fetch_and_add(&sShortReads, 1);
			__sync_fetch_and_add(&sReads, 1);
			continue;
		}
		if (!check_page(buffer, index)) {
			if (__sync_fetch_and_add(&sErrors, 1) < 10) {
				size_t bad = 0;
				while (bad < kWords && buffer[bad] == buffer[0])
					bad++;
				fprintf(stderr, "mapped page %u: word 0 %#llx, word %zu "
					"%#llx\n", index, (unsigned long long)buffer[0], bad,
					bad < kWords ? (unsigned long long)buffer[bad] : 0ULL);
			}
		}
		__sync_fetch_and_add(&sReads, 1);
	}

	munmap(mapping, (size_t)sPages * kPageSize);
	free(buffer);
	return NULL;
}


static void*
writer(void* data)
{
	uint64_t x = (uintptr_t)data * 0xbf58476d1ce4e5b9ULL + 7;
	uint64_t* page = (uint64_t*)malloc(kPageSize);

	while (!sStop) {
		uint32_t index = next_random(x) % sPages;
		fill_page(page, index, (uint32_t)next_random(x) | 1);
		if (pwrite(sFd, page, kPageSize, (off_t)index * kPageSize)
				!= (ssize_t)kPageSize) {
			fprintf(stderr, "pwrite failed: %s\n", strerror(errno));
			__sync_fetch_and_add(&sErrors, 1);
		}
		__sync_fetch_and_add(&sWrites, 1);
	}

	free(page);
	return NULL;
}


static void*
resizer(void*)
{
	uint64_t x = 12345;

	uint64_t* page = (uint64_t*)malloc(kPageSize);

	while (!sStop) {
		uint32_t pages = next_random(x) % sPages;
		bool failed;
		if (sTruncateOnOpen) {
			// opening an existing file with O_CREAT goes through the file
			// system's create hook
			int flags = O_RDWR | O_TRUNC | ((sResizes % 2) != 0 ? O_CREAT : 0);
			int fd = open(sPath, flags, 0644);
			failed = fd < 0;
			if (fd >= 0)
				close(fd);
		} else
			failed = ftruncate(sFd, (off_t)pages * kPageSize) != 0;
		if (!failed && sGrowByWrite) {
			// grow the file again by writing its last page: the file system
			// fills the gap with zeros
			fill_page(page, sPages - 1, 1);
			failed = pwrite(sFd, page, kPageSize,
				(off_t)(sPages - 1) * kPageSize) != (ssize_t)kPageSize;
		} else if (!failed) {
			if (sGrowExclusively)
				pthread_rwlock_wrlock(&sGrowLock);
			failed = ftruncate(sFd, (off_t)sPages * kPageSize) != 0;
			if (sGrowExclusively)
				pthread_rwlock_unlock(&sGrowLock);
		}
		if (failed) {
			fprintf(stderr, "resizing failed: %s\n", strerror(errno));
			__sync_fetch_and_add(&sErrors, 1);
		}
		__sync_fetch_and_add(&sResizes, 1);
		usleep(2000);
	}

	free(page);
	return NULL;
}


static void*
evicter(void*)
{
	while (!sStop) {
#ifdef O_NOCACHE
		int fd = open(sPath, O_RDONLY | O_NOCACHE);
		if (fd >= 0)
			close(fd);
#endif
		__sync_fetch_and_add(&sEvictions, 1);
		usleep(20000);
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int readers = 8;
	int writers = 2;
	int seconds = 10;
	bool resize = false;
	bool evict = false;

	int option;
	while ((option = getopt(argc, argv, "r:w:s:p:b:TGSOEUM")) != -1) {
		switch (option) {
			case 'r':
				readers = atoi(optarg);
				break;
			case 'w':
				writers = atoi(optarg);
				break;
			case 's':
				seconds = atoi(optarg);
				break;
			case 'p':
				sPages = strtoul(optarg, NULL, 0);
				break;
			case 'b':
				sPagesPerRead = strtoul(optarg, NULL, 0);
				break;
			case 'T':
				resize = true;
				break;
			case 'G':
				resize = true;
				sGrowByWrite = true;
				break;
			case 'O':
				resize = true;
				sTruncateOnOpen = true;
				break;
			case 'S':
				resize = true;
				sGrowExclusively = true;
				break;
			case 'E':
				evict = true;
				break;
			case 'U':
				sUncachedReads = true;
				break;
			case 'M':
				sMappedReads = true;
				break;
			default:
				fprintf(stderr, "usage: %s [-r readers] [-w writers] "
					"[-s seconds] [-p pages] [-b pages per read] [-T|-G|-S|-O] "
					"[-E] [-U|-M] path\n", argv[0]);
				return 2;
		}
	}
	if (optind >= argc || sPages < 2 || sPagesPerRead < 1
		|| sPagesPerRead > sPages) {
		fprintf(stderr, "usage: %s [-r readers] [-w writers] [-s seconds] "
			"[-p pages] [-b pages per read] [-T|-G|-S|-O] [-E] [-U|-M] path\n",
			argv[0]);
		return 2;
	}
	sPath = argv[optind];
	if (sUncachedReads && sMappedReads) {
		fprintf(stderr, "-U and -M exclude each other\n");
		return 2;
	}
	if (sGrowExclusively && writers != 0) {
		fprintf(stderr, "-S needs -w 0\n");
		return 2;
	}

	if (sMappedReads) {
		// a page beyond the end of the file faults
		struct sigaction action;
		memset(&action, 0, sizeof(action));
		action.sa_handler = handle_fault;
		sigemptyset(&action.sa_mask);
		sigaction(SIGSEGV, &action, NULL);
		sigaction(SIGBUS, &action, NULL);
	}

	sFd = open(sPath, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (sFd < 0) {
		fprintf(stderr, "open %s: %s\n", sPath, strerror(errno));
		return 1;
	}
	uint64_t* page = (uint64_t*)malloc(kPageSize);
	for (uint32_t i = 0; i < sPages; i++) {
		fill_page(page, i, 1);
		if (write(sFd, page, kPageSize) != (ssize_t)kPageSize) {
			fprintf(stderr, "write: %s\n", strerror(errno));
			return 1;
		}
	}
	free(page);

	int count = readers + writers + 2;
	pthread_t* threads = (pthread_t*)calloc(count, sizeof(pthread_t));
	int started = 0;
	for (int i = 0; i < readers; i++)
		pthread_create(&threads[started++], NULL,
			sMappedReads ? mapped_reader : reader, (void*)(intptr_t)(i + 1));
	for (int i = 0; i < writers; i++)
		pthread_create(&threads[started++], NULL, writer, (void*)(intptr_t)(i + 1));
	if (resize)
		pthread_create(&threads[started++], NULL, resizer, NULL);
	if (evict)
		pthread_create(&threads[started++], NULL, evicter, NULL);

	struct timespec end;
	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += seconds;
	while (true) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > end.tv_sec
			|| (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec)) {
			break;
		}
		usleep(50000);
	}
	sStop = 1;
	for (int i = 0; i < started; i++)
		pthread_join(threads[i], NULL);

	close(sFd);
	unlink(sPath);

	printf("%s: readers %d writers %d pages %u per-read %u resize %d evict %d: "
		"%llu reads (%llu short, %llu zero pages), %llu writes, %llu resizes, "
		"%llu evictions, %llu errors\n",
		sErrors != 0 ? "READRACE FAIL" : "READRACE PASS", readers, writers,
		sPages, sPagesPerRead, resize, evict, (unsigned long long)sReads,
		(unsigned long long)sShortReads, (unsigned long long)sZeroPages,
		(unsigned long long)sWrites, (unsigned long long)sResizes,
		(unsigned long long)sEvictions, (unsigned long long)sErrors);
	return sErrors != 0;
}

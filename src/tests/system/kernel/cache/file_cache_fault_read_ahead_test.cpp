/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Page faults on file mappings that read ahead and map the pages around the
	fault ("vm: read ahead on page faults of file mappings").

	For every madvise() advice (none, MADV_NORMAL, MADV_SEQUENTIAL,
	MADV_RANDOM) and access pattern (forwards, backwards, strided, random),
	the test evicts a file whose size isn't a multiple of the page size from
	the file cache and reads it through a mapping. It checks:
	- that every page holds the file's data, and the end of the last page
	  zeros;
	- that touching a private mapping past the end of the file raises SIGBUS
	  (shared mappings can't extend past it);
	- that writing to a shared mapping after reading it (the pages around a
	  fault are mapped read-only) changes the file;
	- that writing to a private mapping after reading it doesn't.

	Usage: file_cache_fault_read_ahead_test [-v] <directory>
	-v prints how long reading the mapping took for each case.
*/


#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


static const size_t kPageSize = 4096;
static const size_t kPages = 12288;
	// 48 MiB: mmap() prefetches only the first 10 MiB
static const size_t kTail = 1234;			// bytes in the last, partial page
static const off_t kFileSize = (kPages - 1) * kPageSize + kTail;

static int sFailures;
static bool sVerbose;
static sigjmp_buf sJump;


static unsigned char
expected(size_t offset)
{
	const size_t page = offset / kPageSize;
	return (unsigned char)(page * 7 + offset % kPageSize / 64 + 1);
}


#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			if (sFailures++ < 20) { \
				printf("FAIL: " __VA_ARGS__); \
				printf("\n"); \
			} \
		} \
	} while (false)


static double
now()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}


static void
handle_fault(int signal)
{
	siglongjmp(sJump, signal);
}


static void
create_file(const char* path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		exit(1);
	}
	unsigned char* buffer = (unsigned char*)malloc(kFileSize);
	for (off_t i = 0; i < kFileSize; i++)
		buffer[i] = expected(i);
	if (write(fd, buffer, kFileSize) != kFileSize) {
		fprintf(stderr, "write: %s\n", strerror(errno));
		exit(1);
	}
	free(buffer);
	fsync(fd);
	close(fd);
}


static void
evict(const char* path)
{
	// Opening a file with O_NOCACHE removes its pages from the file cache.
	int fd = open(path, O_RDONLY | O_NOCACHE);
	if (fd >= 0)
		close(fd);
}


static size_t
page_of_step(const char* pattern, size_t step)
{
	if (strcmp(pattern, "forwards") == 0)
		return step;
	if (strcmp(pattern, "backwards") == 0)
		return kPages - 1 - step;
	if (strcmp(pattern, "strided") == 0) {
		// every 7th page, wrapping around: covers all pages
		return step * 7 % kPages;
	}
	// random, but covering every page: a permutation
	return (step * 1103 + 17) % kPages;
}


static bool
check_page(const unsigned char* map, size_t page)
{
	const size_t bytes = page == kPages - 1 ? kTail : kPageSize;
	const unsigned char* data = map + page * kPageSize;
	for (size_t i = 0; i < bytes; i += 61) {
		if (data[i] != expected(page * kPageSize + i))
			return false;
	}
	if (data[bytes - 1] != expected(page * kPageSize + bytes - 1))
		return false;
	for (size_t i = bytes; i < kPageSize; i++) {
		if (data[i] != 0)
			return false;
	}
	return true;
}


static void
read_test(const char* path, int advice, const char* adviceName,
	const char* pattern, bool isPrivate)
{
	evict(path);

	int fd = open(path, O_RDONLY);
	// map a page more than the file has, to check the SIGBUS
	const size_t mapSize = (kPages + (isPrivate ? 1 : 0)) * kPageSize;
	unsigned char* map = (unsigned char*)mmap(NULL, mapSize, PROT_READ,
		isPrivate ? MAP_PRIVATE : MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		CHECK(false, "mmap: %s", strerror(errno));
		close(fd);
		return;
	}
	if (advice >= 0) {
		CHECK(madvise(map, mapSize, advice) == 0, "madvise(%s): %s",
			adviceName, strerror(errno));
		CHECK(posix_madvise(map, mapSize, advice) == 0,
			"posix_madvise(%s) failed", adviceName);
	}

	const double start = now();
	size_t bad = 0;
	for (size_t step = 0; step < kPages; step++) {
		const size_t page = page_of_step(pattern, step);
		if (!check_page(map, page) && bad++ < 3) {
			CHECK(false, "%s %s %s: page %zu has wrong data", adviceName,
				pattern, isPrivate ? "private" : "shared", page);
		}
	}

	if (sVerbose) {
		printf("%-10s %-9s %-7s %.3f s\n", adviceName, pattern,
			isPrivate ? "private" : "shared", now() - start);
	}

	int signal = isPrivate ? sigsetjmp(sJump, 1) : SIGBUS;
	if (signal == 0) {
		volatile unsigned char value = map[kPages * kPageSize];
		(void)value;
		CHECK(false, "%s %s: no signal past the end of the file", adviceName,
			pattern);
	} else {
		CHECK(signal == SIGBUS, "%s %s: signal %d past the end of the file",
			adviceName, pattern, signal);
	}

	munmap(map, mapSize);
	close(fd);
}


static void
write_test(const char* path, bool isPrivate)
{
	evict(path);

	int fd = open(path, O_RDWR);
	unsigned char* map = (unsigned char*)mmap(NULL, kFileSize,
		PROT_READ | PROT_WRITE, isPrivate ? MAP_PRIVATE : MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		CHECK(false, "mmap rw: %s", strerror(errno));
		close(fd);
		return;
	}

	// read first: the faults map the pages around them read-only
	volatile unsigned sum = 0;
	for (size_t page = 0; page < kPages; page++)
		sum += map[page * kPageSize];

	// then write to every 3rd page
	for (size_t page = 0; page < kPages; page += 3)
		map[page * kPageSize + 10] = 0xee;

	size_t bad = 0;
	for (size_t page = 0; page < kPages; page += 3) {
		if (map[page * kPageSize + 10] != 0xee && bad++ < 3)
			CHECK(false, "%s rw: page %zu lost its write",
				isPrivate ? "private" : "shared", page);
	}
	if (!isPrivate)
		msync(map, kFileSize, MS_SYNC);
	munmap(map, kFileSize);

	// what the file has now
	unsigned char byte;
	bad = 0;
	for (size_t page = 0; page < kPages; page++) {
		const off_t offset = page * kPageSize + 10;
		if (pread(fd, &byte, 1, offset) != 1) {
			CHECK(false, "pread: %s", strerror(errno));
			break;
		}
		const unsigned char want = !isPrivate && page % 3 == 0
			? 0xee : expected(offset);
		if (byte != want && bad++ < 3) {
			CHECK(false, "%s rw: file page %zu has %#x instead of %#x",
				isPrivate ? "private" : "shared", page, byte, want);
		}
	}
	close(fd);
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "-v") == 0) {
		sVerbose = true;
		argc--;
		argv++;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: %s [-v] <directory>\n", argv[0]);
		return 2;
	}

	struct sigaction action = {};
	action.sa_handler = handle_fault;
	sigemptyset(&action.sa_mask);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGSEGV, &action, NULL);

	char path[1024];
	snprintf(path, sizeof(path), "%s/fault_read_ahead.data", argv[1]);
	create_file(path);

	static const struct {
		int			advice;
		const char*	name;
	} kAdvice[] = {
		{ -1, "none" },
		{ MADV_NORMAL, "normal" },
		{ MADV_SEQUENTIAL, "sequential" },
		{ MADV_RANDOM, "random" },
	};
	static const char* kPatterns[] = {
		"forwards", "backwards", "strided", "random"
	};

	int runs = 0;
	for (size_t a = 0; a < sizeof(kAdvice) / sizeof(kAdvice[0]); a++) {
		for (size_t p = 0; p < sizeof(kPatterns) / sizeof(kPatterns[0]); p++) {
			read_test(path, kAdvice[a].advice, kAdvice[a].name, kPatterns[p],
				false);
			read_test(path, kAdvice[a].advice, kAdvice[a].name, kPatterns[p],
				true);
			runs += 2;
		}
	}

	write_test(path, true);
	write_test(path, false);
	runs += 2;

	unlink(path);

	printf("%s: %d runs, %d failures\n",
		sFailures == 0 ? "FAULTREADAHEAD PASS" : "FAULTREADAHEAD FAIL", runs,
		sFailures);
	return sFailures != 0;
}

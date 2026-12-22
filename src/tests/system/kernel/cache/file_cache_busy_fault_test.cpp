/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	write() from a file mapping whose pages another thread is paging in.

	The file cache copies the caller's buffer while page faults may not wait
	for busy pages, since it could hold one of them itself. A fault on a page
	that another thread is reading in fails then, and cache_io() has to fault
	the buffer in and retry the I/O (see "file_cache: retry I/O when the
	buffer faults on a busy page"). Without that, write() fails with EFAULT,
	and GNU ld reported such failures as "No space left on device".

	The test maps a file that is not in the file cache, pages it in from one
	thread, and write()s every page of the mapping to another file from a
	second thread. It expects no failed write and an output file identical to
	the source.

	Usage: file_cache_busy_fault_test <source> <output> [MiB]

	The source file is created with the given size (default 1024 MiB) unless
	it already exists with at least that size. Its pages are evicted from the
	file cache before the run by opening it with O_NOCACHE.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>


static const size_t kPageSize = 4096;

static const unsigned char* sMap;
static size_t sPages;


static void*
toucher(void*)
{
	volatile unsigned sum = 0;
	for (size_t i = 0; i < sPages; i++)
		sum += sMap[i * kPageSize];
	return NULL;
}


static int
create_source(const char* path, long mib)
{
	struct stat st;
	if (stat(path, &st) == 0 && st.st_size >= (off_t)mib * 1024 * 1024)
		return 0;

	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;

	unsigned char* buffer = (unsigned char*)malloc(1024 * 1024);
	if (buffer == NULL) {
		close(fd);
		return -1;
	}
	for (long m = 0; m < mib; m++) {
		// every page gets its own pattern
		for (size_t i = 0; i < 1024 * 1024; i += kPageSize) {
			memset(buffer + i, (unsigned char)(m * 256 + i / kPageSize),
				kPageSize);
			memcpy(buffer + i, &m, sizeof(m));
		}
		if (write(fd, buffer, 1024 * 1024) != 1024 * 1024) {
			free(buffer);
			close(fd);
			return -1;
		}
	}
	free(buffer);
	fsync(fd);
	close(fd);
	return 0;
}


static void
evict(const char* path)
{
#ifdef O_NOCACHE
	// Opening a file with O_NOCACHE disables its file cache, which flushes
	// and removes all of its pages.
	int fd = open(path, O_RDONLY | O_NOCACHE);
	if (fd >= 0)
		close(fd);
#else
	(void)path;
#endif
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <source> <output> [MiB]\n", argv[0]);
		return 2;
	}
	long mib = argc > 3 ? atol(argv[3]) : 1024;

	if (create_source(argv[1], mib) != 0) {
		fprintf(stderr, "creating %s failed: %s\n", argv[1], strerror(errno));
		return 1;
	}
	evict(argv[1]);

	int fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	struct stat st;
	fstat(fd, &st);
	sPages = st.st_size / kPageSize;
	sMap = (const unsigned char*)mmap(NULL, st.st_size, PROT_READ, MAP_SHARED,
		fd, 0);
	if (sMap == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	int out = open(argv[2], O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		fprintf(stderr, "open %s: %s\n", argv[2], strerror(errno));
		return 1;
	}

	pthread_t thread;
	pthread_create(&thread, NULL, toucher, NULL);

	size_t failures = 0;
	for (size_t i = 0; i < sPages; i++) {
		ssize_t written = write(out, sMap + i * kPageSize, kPageSize);
		if (written != (ssize_t)kPageSize) {
			if (failures++ < 5) {
				printf("page %zu: write = %zd, errno %d (%s)\n", i, written,
					errno, strerror(errno));
			}
			lseek(out, (off_t)(i + 1) * kPageSize, SEEK_SET);
		}
	}
	pthread_join(thread, NULL);

	static unsigned char a[kPageSize];
	size_t mismatches = 0;
	for (size_t i = 0; i < sPages; i++) {
		if (pread(out, a, kPageSize, (off_t)i * kPageSize) != (ssize_t)kPageSize
			|| memcmp(a, sMap + i * kPageSize, kPageSize) != 0) {
			mismatches++;
		}
	}

	printf("%s: %zu pages, %zu failed writes, %zu mismatching pages\n",
		failures != 0 || mismatches != 0 ? "BUSYFAULT FAIL" : "BUSYFAULT PASS",
		sPages, failures, mismatches);

	munmap((void*)sMap, st.st_size);
	close(fd);
	close(out);
	return failures != 0 || mismatches != 0;
}

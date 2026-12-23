/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Uses up memory until the kernel is low on pages, then reads the file
	(or, with "write" as third argument, writes 4 MiB to it) with requests
	of 1 MiB. When pages are low, the file cache passes requests of 64 KiB
	and more through to the read_pages() or write_pages() hook of the file
	system with the caller's buffer, a userland address, instead of its own
	pages. A hook that copies with memcpy() then enters the kernel debugger
	on a CPU with SMAP ("SMAP violation"), so run this where that is
	acceptable.

	Usage: low_memory_read <file> [<free pages to leave> [write]]
	Prints the sum of the bytes read. Exit status: 0 done, 1 error.
*/

#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>


#define CHUNK (1024 * 1024)


static long
free_pages(void)
{
	system_info info;
	get_system_info(&info);
	return (long)(info.max_pages - info.used_pages);
}


int
main(int argc, char** argv)
{
	long keep = 1024;
	int doWrite = 0;
	char* buffer;
	int fd;
	long hogged = 0;
	unsigned long sum = 0;
	long long total = 0;
	ssize_t bytes;
	size_t i;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <file> [<free pages to leave> [write]]\n",
			argv[0]);
		return 1;
	}
	if (argc > 2)
		keep = atol(argv[2]);
	if (argc > 3 && strcmp(argv[3], "write") == 0)
		doWrite = 1;

	buffer = (char*)malloc(CHUNK);
	if (buffer == NULL)
		return 1;
	memset(buffer, 0x5a, CHUNK);

	fd = open(argv[1], doWrite ? O_RDWR : O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}

	printf("free pages before: %ld\n", free_pages());
	while (free_pages() > keep) {
		char* hog = (char*)mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (hog == MAP_FAILED) {
			printf("mmap failed after %ld MiB: %s\n", hogged, strerror(errno));
			break;
		}
		for (i = 0; i < CHUNK; i += B_PAGE_SIZE)
			hog[i] = 1;
		hogged++;
	}
	printf("used up %ld MiB, free pages now: %ld\n", hogged, free_pages());
	fflush(stdout);
	sync();
	snooze(1000000);
	printf("free pages after a second: %ld, buffer at %p\n", free_pages(),
		buffer);
	fflush(stdout);
	sync();

	if (doWrite) {
		for (i = 0; i < 4; i++) {
			bytes = write(fd, buffer, CHUNK);
			if (bytes < 0) {
				printf("write: %s\n", strerror(errno));
				return 1;
			}
			total += bytes;
		}
		printf("wrote %lld bytes of 0x5a\n", total);
	} else {
		while ((bytes = read(fd, buffer, CHUNK)) > 0) {
			for (i = 0; i < (size_t)bytes; i++)
				sum += (unsigned char)buffer[i];
			total += bytes;
		}
		if (bytes < 0) {
			printf("read: %s\n", strerror(errno));
			return 1;
		}
		printf("read %lld bytes, sum %lu\n", total, sum);
	}
	printf("free pages at the end: %ld\n", free_pages());
	close(fd);
	return 0;
}

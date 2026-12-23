/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * Writing no bytes to a regular file with writev() and writev_pos(): the call
 * returns 0 and changes nothing, whatever the bases of the empty vectors are,
 * and empty vectors between others do not matter.
 *
 * usage: vector_io_empty_write_test <file>...
 *
 * Give one file on each file system to test; the files are created and
 * removed. FAT is the interesting one: its write hook hands a write of no
 * bytes on to the file cache. Do not run this on a kernel that calls
 * the write hook for an empty vector.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>


#define FILE_SIZE	5000
#define START		100

static const char* sPath;
static int sChecks;
static int sFailures;
static char sContent[FILE_SIZE + 64];
static char sBack[FILE_SIZE + 64];
static char sBuffer[64];


static void
check(int condition, const char* test, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s, %s: %s (%ld, errno %s)\n", sPath, test, what, value,
		strerror(errno));
}


/* The file must be "size" bytes long and hold what sContent does. */
static void
check_file(int fd, const char* test, long size)
{
	struct stat st;
	ssize_t bytes;

	st.st_size = -1;
	fstat(fd, &st);
	check(st.st_size == size, test, "file size", (long)st.st_size);
	bytes = pread(fd, sBack, sizeof(sBack), 0);
	check(bytes == size, test, "bytes read back", (long)bytes);
	check(memcmp(sBack, sContent, size) == 0, test, "file contents", 0);
}


static void
test_empty(int fd, const char* test, const struct iovec* vecs, int count,
	off_t start)
{
	ssize_t bytes;
	off_t pos;

	lseek(fd, start, SEEK_SET);
	errno = 0;
	bytes = writev(fd, vecs, count);
	check(bytes == 0, test, "writev() returns 0", (long)bytes);
	pos = lseek(fd, 0, SEEK_CUR);
	check(pos == start, test, "position after writev()", (long)pos);

	errno = 0;
	bytes = writev_pos(fd, start, vecs, count);
	check(bytes == 0, test, "writev_pos() returns 0", (long)bytes);
	check_file(fd, test, FILE_SIZE);
}


static void
test_file(const char* path)
{
	static const long kStarts[] = { 0, START, 4096, FILE_SIZE,
		FILE_SIZE + 3000 };
	struct iovec vecs[5];
	ssize_t bytes;
	off_t position;
	int fd;
	int i;

	sPath = path;
	for (i = 0; i < FILE_SIZE; i++)
		sContent[i] = (char)(i * 7 + i / 256);
	memset(sBuffer, 'x', sizeof(sBuffer));

	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	check(fd >= 0, "setup", "open()", fd);
	if (fd < 0)
		return;
	bytes = write(fd, sContent, FILE_SIZE);
	check(bytes == FILE_SIZE, "setup", "write()", (long)bytes);

	for (i = 0; i < (int)(sizeof(kStarts) / sizeof(kStarts[0])); i++) {
		memset(vecs, 0, sizeof(vecs));
		vecs[0].iov_base = sBuffer;
		test_empty(fd, "one vector with a buffer", vecs, 1, kStarts[i]);
		vecs[1].iov_base = sBuffer + 1;
		vecs[2].iov_base = sBuffer + 2;
		test_empty(fd, "three vectors with a buffer", vecs, 3, kStarts[i]);
		vecs[1].iov_base = NULL;
		vecs[2].iov_base = (void*)16;
		test_empty(fd, "vectors with different bases", vecs, 3, kStarts[i]);
		vecs[0].iov_base = NULL;
		test_empty(fd, "one vector without a buffer", vecs, 1, kStarts[i]);
	}

	/* empty vectors around ones that do have something to write */
	for (i = 0; i < 5; i++) {
		vecs[i].iov_base = sBuffer + i;
		vecs[i].iov_len = i % 2 == 1 ? 10 : 0;
	}
	lseek(fd, START, SEEK_SET);
	errno = 0;
	bytes = writev(fd, vecs, 5);
	check(bytes == 20, "mixed", "writev() returns 20", (long)bytes);
	bytes = lseek(fd, 0, SEEK_CUR);
	check(bytes == START + 20, "mixed", "position", (long)bytes);
	memset(sContent + START, 'x', 20);
	check_file(fd, "mixed", FILE_SIZE);
	close(fd);

	/* and at the end of a file that is appended to */
	fd = open(path, O_RDWR | O_APPEND);
	check(fd >= 0, "append", "open()", fd);
	if (fd >= 0) {
		vecs[1].iov_len = vecs[3].iov_len = 0;
		errno = 0;
		bytes = writev(fd, vecs, 5);
		check(bytes == 0, "append", "writev() returns 0", (long)bytes);
		check_file(fd, "append", FILE_SIZE);

		/* nothing is appended, so the position does not move to the end */
		position = lseek(fd, START, SEEK_SET);
		bytes = writev(fd, vecs, 5);
		position = lseek(fd, 0, SEEK_CUR);
		check(bytes == 0 && position == START, "append",
			"writev() of no bytes leaves the position", (long)position);
		lseek(fd, START, SEEK_SET);
		bytes = write(fd, sBuffer, 0);
		position = lseek(fd, 0, SEEK_CUR);
		check(bytes == 0 && position == START, "append",
			"write() of no bytes leaves the position", (long)position);
		vecs[4].iov_len = 5;
		errno = 0;
		bytes = writev(fd, vecs, 5);
		check(bytes == 5, "append", "writev() returns 5", (long)bytes);
		memset(sContent + FILE_SIZE, 'x', 5);
		check_file(fd, "append of 5 bytes", FILE_SIZE + 5);
		close(fd);
	}
	unlink(path);
}


int
main(int argc, char** argv)
{
	int i;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <file>...\n", argv[0]);
		return 2;
	}
	for (i = 1; i < argc; i++)
		test_file(argv[i]);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

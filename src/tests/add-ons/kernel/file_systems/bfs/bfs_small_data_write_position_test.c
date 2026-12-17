/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	Positional attribute writes on BFS (Haiku ticket #1242).
	fs_write_attr() at position 0 replaces the value, at another position it
	keeps the data around the write, whether the attribute lives in the
	inode's small_data section or in an attribute file, and when a write moves
	it from one to the other.
	Run in a directory on a BFS volume.
*/


#include <fcntl.h>
#include <fs_attr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <TypeConstants.h>


static const char* kAttribute = "test:position";
static int sFile = -1;
static int sFailures = 0;


static void
put(off_t position, const void* data, size_t length)
{
	ssize_t written = fs_write_attr(sFile, kAttribute, B_RAW_TYPE, position,
		data, length);
	if (written != (ssize_t)length) {
		printf("fs_write_attr(%lld, %zu) returned %zd\n", (long long)position,
			length, written);
		exit(2);
	}
}


static void
expect(const char* name, const void* expected, size_t expectedSize)
{
	attr_info info;
	if (fs_stat_attr(sFile, kAttribute, &info) != 0) {
		perror("fs_stat_attr");
		exit(2);
	}

	char* buffer = (char*)calloc(1, expectedSize + 16);
	ssize_t bytesRead = fs_read_attr(sFile, kAttribute, B_RAW_TYPE, 0, buffer,
		expectedSize + 16);
	bool ok = info.size == (off_t)expectedSize
		&& bytesRead == (ssize_t)expectedSize
		&& memcmp(buffer, expected, expectedSize) == 0;
	printf("%s: %s (size %lld, read %zd)\n", ok ? "PASS" : "FAIL", name,
		(long long)info.size, bytesRead);
	if (!ok)
		sFailures++;
	free(buffer);
}


int
main()
{
	sFile = open("bfs-small-data-position", O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (sFile < 0) {
		perror("open");
		return 2;
	}
	unlink("bfs-small-data-position");

	// new small_data attribute written behind its start
	put(2, "XY", 2);
	expect("new attribute written at 2 is zero filled", "\0\0XY", 4);

	// small_data: overwrite in the middle keeps the rest
	fs_remove_attr(sFile, kAttribute);
	put(0, "abcdef", 6);
	put(2, "XY", 2);
	expect("small_data write at 2 keeps the tail", "abXYef", 6);

	// small_data: write past the end extends
	put(8, "ZZ", 2);
	expect("small_data write past the end extends", "abXYef\0\0ZZ", 10);

	// small_data: position 0 still replaces the value
	put(0, "q", 1);
	expect("write at 0 replaces the value", "q", 1);

	// small_data to attribute file: the current value is kept
	put(0, "abcdef", 6);
	put(4096, "XY", 2);
	char* large = (char*)calloc(1, 4098);
	memcpy(large, "abcdef", 6);
	memcpy(large + 4096, "XY", 2);
	expect("write at 4096 moves the value into a file and keeps it", large,
		4098);

	// attribute file: a short write at 2 must not move it back and lose data
	put(2, "12", 2);
	memcpy(large + 2, "12", 2);
	expect("short write into an attribute file keeps its contents", large,
		4098);

	// attribute file: replacing at 0 with something small is fine again
	put(0, "small", 5);
	expect("write at 0 replaces an attribute file", "small", 5);

	// many attributes in small_data, one of them grows in the middle
	fs_remove_attr(sFile, kAttribute);
	put(0, "first", 5);
	fs_write_attr(sFile, "test:after", B_RAW_TYPE, 0, "after", 5);
	put(5, "+second", 7);
	expect("growing a small_data value keeps the following one",
		"first+second", 12);
	char after[8] = {};
	ssize_t bytesRead = fs_read_attr(sFile, "test:after", B_RAW_TYPE, 0, after,
		sizeof(after));
	bool ok = bytesRead == 5 && memcmp(after, "after", 5) == 0;
	printf("%s: following attribute intact\n", ok ? "PASS" : "FAIL");
	if (!ok)
		sFailures++;

	free(large);
	close(sFile);
	printf("%d failures\n", sFailures);
	return sFailures != 0;
}

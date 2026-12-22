/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Shrinks a file to an offset inside a block, grows it to the end of that
	block, then further, with another file taking the blocks in between, and
	checks both files after mounting the volume again.

	bfs_get_file_map() extended a map that ended inside the file's last block
	by a whole block size from there, past the end of the block. The file
	cache kept that part of the map when the file grew, and wrote the file's
	next block to the disk block that followed its last one: into another
	file, while the file's own new block was never written (#10765, #12676,
	#16605).

	Usage: bfs_file_map_regrow_test <device> <mount-point> [rounds]
	The device is initialized (BFS picks 2048 byte blocks for disks of a few
	GB and more): everything on it
	is lost.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* sDevice;
static const char* sMount;


static int
run(const char* command)
{
	int status = system(command);
	if (status != 0)
		fprintf(stderr, "command failed (%d): %s\n", status, command);
	return status;
}


static void
fill(char* buffer, size_t size, char tag, off_t offset)
{
	for (size_t i = 0; i < size; i++)
		buffer[i] = tag + (char)(((offset + i) / 100) % 20);
}


static int
write_at(const char* path, int flags, off_t offset, size_t size, char tag)
{
	char buffer[8192];
	fill(buffer, size, tag, offset);
	int fd = open(path, O_WRONLY | flags, 0644);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	ssize_t written = pwrite(fd, buffer, size, offset);
	fsync(fd);
	close(fd);
	return written == (ssize_t)size ? 0 : -1;
}


static int
truncate_to(const char* path, off_t size)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0 || ftruncate(fd, size) != 0) {
		perror(path);
		return -1;
	}
	fsync(fd);
	close(fd);
	return 0;
}


/*!	Checks that \a path holds \a size bytes as fill() made them with \a tag,
	except \a altTag from \a altFrom on. Returns the number of wrong bytes.
*/
static long
check(const char* path, off_t size, char tag, off_t altFrom, char altTag)
{
	char buffer[8192];
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	ssize_t bytes = read(fd, buffer, sizeof(buffer));
	close(fd);
	if (bytes != size) {
		printf("  %s: %zd bytes instead of %lld\n", path, bytes,
			(long long)size);
		return 1;
	}

	long wrong = 0;
	off_t first = -1;
	for (off_t i = 0; i < size; i++) {
		char expected[1];
		fill(expected, 1, i >= altFrom ? altTag : tag, i);
		if (buffer[i] != expected[0]) {
			if (first < 0)
				first = i;
			wrong++;
		}
	}
	if (wrong != 0) {
		printf("  %s: %ld wrong bytes, the first at %lld\n", path, wrong,
			(long long)first);
	}
	return wrong;
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <device> <mount-point> [rounds]\n",
			argv[0]);
		return 2;
	}
	sDevice = argv[1];
	sMount = argv[2];
	int rounds = argc > 3 ? atoi(argv[3]) : 5;
	const char* fs = argc > 4 ? argv[4] : "bfs";
	setvbuf(stdout, NULL, _IOLBF, 0);

	char command[4096];
	if (strcmp(fs, "bfs") == 0) {
		snprintf(command, sizeof(command), "unmount %s 2>/dev/null;"
			" echo yes | mkfs -t bfs %s RegrowTest > /dev/null 2>&1"
			" && mkdir -p %s && mount -t bfs %s %s",
			sMount, sDevice, sMount, sDevice, sMount);
	} else {
		snprintf(command, sizeof(command), "unmount %s 2>/dev/null;"
			" mkdir -p %s && mount -t %s %s %s && rm -f %s/a* %s/b*",
			sMount, sMount, fs, sDevice, sMount, sMount, sMount);
	}
	if (run(command) != 0)
		return 1;

	int failures = 0;
	for (int round = 1; round <= rounds; round++) {
		char a[1024], b[1024];
		snprintf(a, sizeof(a), "%s/a%d", sMount, round);
		snprintf(b, sizeof(b), "%s/b%d", sMount, round);

		// A gets a block and keeps 1500 bytes of it: its map now ends there
		if (write_at(a, O_CREAT | O_TRUNC, 0, 2048, 'a') != 0
			|| truncate_to(a, 1500) != 0)
			return 1;
		// A grows to the end of the next block, which follows its first;
		// the map is extended from 1500 on, with blocks preallocated after
		// the file's end, which are freed when it is closed
		if (write_at(a, 0, 1500, 2596, 'k') != 0)
			return 1;
		// B takes the blocks after A's
		if (write_at(b, O_CREAT | O_TRUNC, 0, 4096, 'B') != 0)
			return 1;
		// A grows by another block
		if (write_at(a, 0, 4096, 2048, 'k') != 0)
			return 1;

		snprintf(command, sizeof(command),
			"unmount %s && mount -t %s %s %s", sMount, fs, sDevice, sMount);
		if (run(command) != 0)
			return 1;

		long wrong = check(a, 6144, 'a', 1500, 'k');
		wrong += check(b, 4096, 'B', 4096, 'B');
		printf("round %d: %s\n", round, wrong == 0 ? "both files intact"
			: "corrupt");
		if (wrong != 0)
			failures++;
	}

	snprintf(command, sizeof(command), "unmount %s", sMount);
	run(command);

	if (failures != 0) {
		printf("FAIL: %d of %d rounds\n", failures, rounds);
		return 1;
	}
	printf("PASS: %d rounds\n", rounds);
	return 0;
}

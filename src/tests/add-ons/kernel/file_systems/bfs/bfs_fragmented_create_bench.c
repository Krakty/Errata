/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Measures creating small files on a fragmented BFS volume, the way a
	source unpack does: the block allocator searched the bitmap of the
	volume bit by bit for every allocation once its free space was in
	small pieces.

	Usage: bfs_fragmented_create_bench <device> <mount-point>
		[fill-files] [files]
	The device is initialized: everything on it is lost. It is filled with
	<fill-files> small files (default 120000), every other one is removed,
	then <files> (default 20000) new small files are created and timed.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>


static char sMount[1024];


static int
run(const char* command)
{
	int status = system(command);
	if (status != 0)
		fprintf(stderr, "command failed (%d): %s\n", status, command);
	return status;
}


static int
write_file(const char* path, size_t size)
{
	static char buffer[65536];
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	memset(buffer, 'x', size < sizeof(buffer) ? size : sizeof(buffer));
	ssize_t written = write(fd, buffer, size);
	close(fd);
	return written == (ssize_t)size ? 0 : -1;
}


static double
now()
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec + time.tv_nsec / 1e9;
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <device> <mount-point> [fill-files] "
			"[files]\n", argv[0]);
		return 1;
	}
	const char* device = argv[1];
	strlcpy(sMount, argv[2], sizeof(sMount));
	int fillFiles = argc > 3 ? atoi(argv[3]) : 120000;
	int files = argc > 4 ? atoi(argv[4]) : 20000;

	char command[4200];
	snprintf(command, sizeof(command), "unmount %s 2>/dev/null;"
		" mkfs -q -t bfs -o \"block_size 2048\" %s Fragmented > /dev/null 2>&1"
		" && mkdir -p %s && mount -t bfs %s %s",
		sMount, device, sMount, device, sMount);
	if (run(command) != 0)
		return 1;

	// fill: files of 1 to 12 blocks, 1000 per directory
	srand(1);
	char path[2048];
	double start = now();
	for (int i = 0; i < fillFiles; i++) {
		if (i % 1000 == 0) {
			snprintf(path, sizeof(path), "%s/fill%d", sMount, i / 1000);
			mkdir(path, 0755);
		}
		snprintf(path, sizeof(path), "%s/fill%d/f%d", sMount, i / 1000, i);
		if (write_file(path, 2048 * (1 + rand() % 12) - rand() % 2048)
				!= 0) {
			fprintf(stderr, "filling stopped at %d files: %s\n", i,
				strerror(errno));
			fillFiles = i;
			break;
		}
	}
	for (int i = 0; i < fillFiles; i += 2) {
		snprintf(path, sizeof(path), "%s/fill%d/f%d", sMount, i / 1000, i);
		unlink(path);
	}
	snprintf(command, sizeof(command), "sync; unmount %s && mount -t bfs %s %s",
		sMount, device, sMount);
	if (run(command) != 0)
		return 1;
	printf("filled with %d files and removed every other one in %.1f s\n",
		fillFiles, now() - start);

	// measure: small files, 500 per directory, as an unpacked source tree
	struct tms before, after;
	times(&before);
	start = now();
	for (int i = 0; i < files; i++) {
		if (i % 500 == 0) {
			snprintf(path, sizeof(path), "%s/new%d", sMount, i / 500);
			mkdir(path, 0755);
		}
		snprintf(path, sizeof(path), "%s/new%d/n%d", sMount, i / 500, i);
		if (write_file(path, 512 + rand() % 16384) != 0) {
			fprintf(stderr, "creating failed at %d: %s\n", i,
				strerror(errno));
			return 1;
		}
	}
	snprintf(command, sizeof(command), "sync");
	run(command);
	double elapsed = now() - start;
	times(&after);
	long ticks = sysconf(_SC_CLK_TCK);
	double system = (double)(after.tms_stime - before.tms_stime) / ticks;

	printf("created %d files in %.2f s: %.0f files/s, %.2f s in the kernel"
		" (%.0f%%)\n", files, elapsed, files / elapsed, system,
		100 * system / elapsed);

	snprintf(command, sizeof(command), "checkfs -c %s 2>&1 | grep -E "
		"'not allocated|already set|could be freed'", sMount);
	run(command);
	snprintf(command, sizeof(command), "unmount %s", sMount);
	run(command);
	return 0;
}

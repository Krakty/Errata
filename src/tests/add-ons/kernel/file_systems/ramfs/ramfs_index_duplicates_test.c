/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Many nodes of one ramfs volume with the same name, size and modification
	time: a query for that name, size or time must find all of them. The
	index trees looked for the first node of a key only along the left
	children of the first match, so a query started in the middle of the
	nodes with that key and missed the others. On 64 bit systems the
	last_modified index also declared int32 keys for time_t ones, and "=="
	found nothing.

	Usage: ramfs_index_duplicates_test <mount point> [files=1000]
	Mounts a ramfs at <mount point> (created if needed) and unmounts it.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <fs_query.h>
#include <fs_volume.h>


static int
count(dev_t device, const char* predicate)
{
	DIR* query = fs_open_query(device, predicate, 0);
	if (query == NULL) {
		fprintf(stderr, "fs_open_query(%s): %s\n", predicate, strerror(errno));
		return -1;
	}

	int found = 0;
	while (fs_read_query(query) != NULL)
		found++;
	fs_close_query(query);
	return found;
}


static int
check(dev_t device, const char* predicate, int expected)
{
	int found = count(device, predicate);
	printf("%-50s %5d of %d\n", predicate, found, expected);
	return found == expected ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <mount point> [files]\n", argv[0]);
		return 2;
	}
	const char* mountPoint = argv[1];
	int files = argc > 2 ? atoi(argv[2]) : 1000;

	mkdir(mountPoint, 0755);
	if (fs_mount_volume(mountPoint, NULL, "ramfs", 0, NULL) < 0) {
		fprintf(stderr, "mounting ramfs: %s\n", strerror(errno));
		return 2;
	}

	const time_t when = 1700000000;
	const int size = 4321;
	char buffer[4321];
	memset(buffer, 'x', sizeof(buffer));

	struct stat st;
	stat(mountPoint, &st);
	dev_t device = st.st_dev;

	for (int i = 0; i < files; i++) {
		// every file is called "same", in a directory of its own
		char path[1024];
		snprintf(path, sizeof(path), "%s/%d", mountPoint, i);
		mkdir(path, 0755);
		strlcat(path, "/same", sizeof(path));
		int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (fd < 0 || write(fd, buffer, size) != size) {
			fprintf(stderr, "%s: %s\n", path, strerror(errno));
			return 2;
		}
		close(fd);
		struct timeval times[2] = {{when, 0}, {when, 0}};
		utimes(path, times);
	}

	char predicate[256];
	int failures = 0;
	failures += check(device, "name==same", files);
	snprintf(predicate, sizeof(predicate), "size==%d", size);
	failures += check(device, predicate, files);
	snprintf(predicate, sizeof(predicate), "last_modified==%ld",
		(long)when);
	failures += check(device, predicate, files);
	snprintf(predicate, sizeof(predicate),
		"(last_modified>=%ld)&&(last_modified<=%ld)", (long)when, (long)when);
	failures += check(device, predicate, files);

	if (fs_unmount_volume(mountPoint, B_FORCE_UNMOUNT) != 0)
		fprintf(stderr, "unmounting: %s\n", strerror(errno));

	if (failures != 0) {
		printf("FAIL: %d queries\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}

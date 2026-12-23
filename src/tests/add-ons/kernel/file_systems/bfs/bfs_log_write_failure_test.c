/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The block allocator's counters after a transaction was aborted.

	The allocator counts the free blocks of the volume and of each
	allocation group. When a transaction is aborted, the block cache puts
	the block bitmap back, and the allocator recounts the groups the
	transaction changed. The test makes transactions fail in the ways BFS
	offers for that, and compares the free blocks the mounted volume
	reports with the free blocks in the bitmap on the device, after a sync:

	  create      BFS_IOCTL_FAIL_NEXT_TRANSACTION, then a file is created:
	              the new inode is removed again, and the file can be
	              created afterwards.
	  too-large   BFS_IOCTL_FAIL_NEXT_LOG_WRITE: growing a file fails when
	              its transaction is written to the log, as if it were too
	              large for the log. Once right after a sync, and once with
	              an earlier transaction that is not in the log yet.
	  no-memory   the same, failing as if there were no memory. That used
	              to abort the earlier transaction as well, which had grown
	              another file, and whose inode in memory still had the
	              blocks: the caller checks the volume afterwards.

	bfs_log_write_failure_test DEVICE MOUNTPOINT
	DEVICE holds a BFS volume that is not mounted, and that the test may
	change; MOUNTPOINT is an empty directory. Must be run as root.
	Exits with 0 if all counts match, 1 if not, 2 if the test could not run.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <fs_volume.h>
#include <OS.h>

#include "bfs_control.h"


static const char* sDevice;
static const char* sMountPoint;
static int sFailures;


static void
fatal(const char* what)
{
	printf("could not %s: %s\n", what, strerror(errno));
	exit(2);
}


static off_t
free_blocks(void)
{
	struct statvfs info;
	if (statvfs(sMountPoint, &info) != 0)
		fatal("statvfs");
	return info.f_bfree;
}


/*!	Counts the free blocks in the block bitmap on the device. */
static off_t
free_in_bitmap(void)
{
	sync();
	snooze(300000);
	sync();

	int fd = open(sDevice, O_RDONLY);
	if (fd < 0)
		fatal("open the device");

	uint8 superBlock[1024];
	if (pread(fd, superBlock, sizeof(superBlock), 0)
			!= (ssize_t)sizeof(superBlock)) {
		fatal("read the super block");
	}
	uint32 blockSize;
	int64 numBlocks;
	memcpy(&blockSize, superBlock + 512 + 40, sizeof(blockSize));
	memcpy(&numBlocks, superBlock + 512 + 48, sizeof(numBlocks));

	size_t size = (numBlocks + 7) / 8;
	uint8* bitmap = (uint8*)malloc(size);
	if (bitmap == NULL || pread(fd, bitmap, size, blockSize) != (ssize_t)size)
		fatal("read the block bitmap");
	close(fd);

	off_t freeBlocks = 0;
	for (int64 i = 0; i < numBlocks; i++) {
		if ((bitmap[i / 8] & (1 << (i % 8))) == 0)
			freeBlocks++;
	}
	free(bitmap);
	return freeBlocks;
}


static void
remount(void)
{
	sync();
	if (fs_unmount_volume(sMountPoint, 0) != B_OK)
		fatal("unmount");
	if (fs_mount_volume(sMountPoint, sDevice, "bfs", 0, NULL) < 0)
		fatal("mount");
}


static int
open_file(const char* name, int mode)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%s", sMountPoint, name);
	return open(path, mode, 0644);
}


static void
inject(int file, uint32 command, uint32 how)
{
	int result = command == BFS_IOCTL_FAIL_NEXT_TRANSACTION
		? ioctl(file, command) : ioctl(file, command, &how, sizeof(how));
	if (result != 0)
		fatal("make the next transaction fail");
}


static void
compare(const char* what, off_t expected, off_t mounted, off_t inBitmap)
{
	bool ok = mounted == inBitmap && (expected < 0 || mounted == expected);
	printf("%s: %s: %" B_PRIdOFF " blocks free after the failure, %"
		B_PRIdOFF " in the bitmap", ok ? "ok" : "FAIL", what, mounted,
		inBitmap);
	if (expected >= 0)
		printf(", %" B_PRIdOFF " before", expected);
	printf("\n");
	if (!ok)
		sFailures++;
}


static void
expect(bool condition, const char* what)
{
	printf("%s: %s\n", condition ? "ok" : "FAIL", what);
	if (!condition)
		sFailures++;
}


/*!	A file is created in a transaction that fails. */
static void
test_create(void)
{
	remount();
	int directory = open(sMountPoint, O_RDONLY);
	if (directory < 0)
		fatal("open the mount point");

	off_t before = free_blocks();
	inject(directory, BFS_IOCTL_FAIL_NEXT_TRANSACTION, 0);
	int file = open_file("created", O_CREAT | O_EXCL | O_RDWR);
	expect(file < 0, "creating a file in a failing transaction fails");
	if (file >= 0)
		close(file);
	off_t mounted = free_blocks();
	compare("create", before, mounted, free_in_bitmap());

	char path[B_PATH_NAME_LENGTH];
	struct stat st;
	snprintf(path, sizeof(path), "%s/created", sMountPoint);
	expect(stat(path, &st) != 0 && errno == ENOENT,
		"the file does not exist afterwards");

	// the same again, and this time it is to work, and to be usable
	file = open_file("created", O_CREAT | O_EXCL | O_RDWR);
	expect(file >= 0, "creating the file works afterwards");
	if (file >= 0) {
		char buffer[4096];
		memset(buffer, 'c', sizeof(buffer));
		bool written = true;
		for (int i = 0; i < 64; i++)
			written &= write(file, buffer, sizeof(buffer)) == sizeof(buffer);
		expect(written, "writing 256 KiB to it");
		close(file);
		expect(unlink(path) == 0, "removing it");
	}
	close(directory);
}


/*!	Growing a file fails when its transaction is written to the log.
	If \a batched, another file was grown before, in a transaction that is
	not in the log yet.
*/
static void
test_log_write(uint32 how, bool batched)
{
	char what[64];
	snprintf(what, sizeof(what), "%s%s",
		how == BFS_FAIL_LOG_WRITE_TOO_LARGE ? "too-large" : "no-memory",
		batched ? ", after another transaction" : ", after a sync");

	remount();
	int file = open_file("grown", O_CREAT | O_RDWR);
	int other = open_file("other", O_CREAT | O_RDWR);
	if (file < 0 || other < 0)
		fatal("create the files");
	if (ftruncate(file, 1) != 0 || ftruncate(other, 1) != 0)
		fatal("set their size");
	sync();
	snooze(500000);
	sync();

	off_t before = free_blocks();
	if (batched) {
		if (ftruncate(other, 1024 * 1024) != 0)
			fatal("grow the other file");
		// that one stays
		before = -1;
	}

	inject(file, BFS_IOCTL_FAIL_NEXT_LOG_WRITE, how);
	int result = ftruncate(file, 4 * 1024 * 1024);
	expect(result != 0, "growing a file fails when the log write does");
	off_t mounted = free_blocks();
	compare(what, before, mounted, free_in_bitmap());

	struct stat st;
	expect(fstat(other, &st) == 0
			&& st.st_size == (batched ? 1024 * 1024 : 1),
		"the other file has the size it was given");
	close(file);
	close(other);
}


int
main(int argc, char** argv)
{
	if (argc != 3) {
		printf("usage: %s DEVICE MOUNTPOINT\n", argv[0]);
		return 2;
	}
	sDevice = argv[1];
	sMountPoint = argv[2];

	if (fs_mount_volume(sMountPoint, sDevice, "bfs", 0, NULL) < 0)
		fatal("mount");

	test_create();
	test_log_write(BFS_FAIL_LOG_WRITE_TOO_LARGE, false);
	test_log_write(BFS_FAIL_LOG_WRITE_TOO_LARGE, true);
	test_log_write(BFS_FAIL_LOG_WRITE_NO_MEMORY, false);
	test_log_write(BFS_FAIL_LOG_WRITE_NO_MEMORY, true);

	sync();
	if (fs_unmount_volume(sMountPoint, 0) != B_OK)
		fatal("unmount");

	printf("%d failures\n", sFailures);
	return sFailures != 0;
}

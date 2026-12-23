/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Mounting a BFS volume whose block bitmap does not reserve the bitmap
	and the log, and using it at once.

	When a volume is mounted, a thread scans the block bitmap, with the
	block allocator locked. If the blocks of the bitmap and the log are not
	all marked as used, it marks them, in a transaction. It used to start
	that transaction with the allocator lock held, while everyone else
	locks the journal first: a thread that created a file in the meantime
	had the journal, and waited for the allocator, and the scanning thread
	waited for the journal. Neither returned, nor did anything else that
	needed a transaction on the volume.

	The test clears the bit of a bitmap block in the bitmap of the unmounted
	volume, mounts it, and creates a file right away. The scan has to take
	longer than that, so the volume should be large and its device slow to
	read from: 8 GiB with a block size of 1024 have a bitmap of 1 MiB, and
	QEMU's "-drive ...,throttling.bps-read=262144" makes reading it take
	4 seconds.

	bfs_reserved_repair_test DEVICE MOUNTPOINT
	DEVICE holds a BFS volume that is not mounted, and that the test may
	change; MOUNTPOINT is an empty directory. Must be run as root.
	Exits with 0 if the file was created and the bitmap repaired, 1 if not,
	2 if the test could not run, or if the scan was done before the file
	was created (the run says nothing then). If the file is not created
	within 120 seconds, that is reported as a failure, on the standard
	output and in the system log; the test may be unable to exit then.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <fs_volume.h>
#include <OS.h>


#define DEADLINE (120 * 1000000LL)
#define DAMAGED_BLOCK 3
	// a block of the bitmap, on any volume of more than 16 MiB

static int32 sDone;


static void
report(const char* format, ...)
{
	char buffer[512];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);

	printf("%s\n", buffer);
	fflush(stdout);
	debug_printf("bfs_reserved_repair_test: %s\n", buffer);
}


static void
fatal(const char* what)
{
	report("could not %s: %s", what, strerror(errno));
	exit(2);
}


/*!	Returns whether DAMAGED_BLOCK is marked as used in the bitmap on the
	device, and clears that bit if \a clear.
*/
static bool
bitmap_bit(const char* device, bool clear)
{
	int fd = open(device, clear ? O_RDWR : O_RDONLY);
	if (fd < 0)
		fatal("open the device");

	uint8 superBlock[1024];
	if (pread(fd, superBlock, sizeof(superBlock), 0)
			!= (ssize_t)sizeof(superBlock)) {
		fatal("read the super block");
	}
	uint32 blockSize;
	memcpy(&blockSize, superBlock + 512 + 40, sizeof(blockSize));
	if (blockSize < 1024 || blockSize > 8192)
		fatal("find the block size");

	// the bitmap starts with the second block
	uint8* block = (uint8*)malloc(blockSize);
	if (block == NULL || pread(fd, block, blockSize, blockSize)
			!= (ssize_t)blockSize) {
		fatal("read the block bitmap");
	}

	bool set = (block[DAMAGED_BLOCK / 8] & (1 << (DAMAGED_BLOCK % 8))) != 0;
	if (clear) {
		block[DAMAGED_BLOCK / 8] &= ~(1 << (DAMAGED_BLOCK % 8));
		if (pwrite(fd, block, blockSize, blockSize) != (ssize_t)blockSize)
			fatal("write the block bitmap");
	}

	free(block);
	close(fd);
	return set;
}


static void*
watchdog_thread(void* _unused)
{
	bigtime_t start = system_time();
	while (atomic_get(&sDone) == 0) {
		if (system_time() - start > DEADLINE) {
			report("FAIL: creating a file on the volume has not returned "
				"after %d seconds", (int)(DEADLINE / 1000000));
			report("1 failures");
			_exit(1);
		}
		snooze(10000);
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	if (argc != 3) {
		printf("usage: %s DEVICE MOUNTPOINT\n", argv[0]);
		return 2;
	}
	const char* device = argv[1];
	const char* mountPoint = argv[2];

	if (!bitmap_bit(device, true))
		fatal("find the bitmap's blocks marked as used");
	if (bitmap_bit(device, false))
		fatal("clear a bit of the block bitmap");
	report("block %d is marked as free on the device now", DAMAGED_BLOCK);

	pthread_t watchdog;
	if (pthread_create(&watchdog, NULL, watchdog_thread, NULL) != 0)
		fatal("start a thread");

	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/created-during-the-scan", mountPoint);

	bigtime_t start = system_time();
	if (fs_mount_volume(mountPoint, device, "bfs", 0, NULL) < 0)
		fatal("mount");
	bigtime_t mounted = system_time();

	int file = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
	int error = errno;
	bigtime_t created = system_time();
	atomic_set(&sDone, 1);
	pthread_join(watchdog, NULL);

	int failures = 0;
	report("mounting took %.2f s, creating a file %.2f s",
		(mounted - start) / 1e6, (created - mounted) / 1e6);
	if (file < 0) {
		report("FAIL: creating a file: %s", strerror(error));
		failures++;
	} else {
		char buffer[4096];
		memset(buffer, 'r', sizeof(buffer));
		if (write(file, buffer, sizeof(buffer)) != (ssize_t)sizeof(buffer)) {
			report("FAIL: writing to the file: %s", strerror(errno));
			failures++;
		}
		close(file);
	}

	// Mounting or creating the file had to wait for the scan, or the scan
	// was over before either needed a transaction.
	bool conclusive = created - start > 500000;

	sync();
	if (fs_unmount_volume(mountPoint, 0) != B_OK)
		fatal("unmount");

	if (bitmap_bit(device, false))
		report("ok: block %d is marked as used again", DAMAGED_BLOCK);
	else {
		report("FAIL: block %d is still marked as free", DAMAGED_BLOCK);
		failures++;
	}

	report("%d failures", failures);
	if (failures != 0)
		return 1;
	if (!conclusive) {
		report("inconclusive: the file was created without waiting for the "
			"scan of the bitmap, which may have been over already");
		return 2;
	}
	return 0;
}

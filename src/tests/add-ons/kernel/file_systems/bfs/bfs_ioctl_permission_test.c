/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Who may use the ioctls of BFS that change a volume.

	BFS_IOCTL_RESIZE, the three ioctls of a check (which repairs, with the
	flags for it) and BFS_IOCTL_UPDATE_BOOT_BLOCK had no permission check:
	every user who could open any file or directory of a volume could grow
	the volume to the size of its partition, run or end a check, and write
	into the first block.

	bfs_ioctl_permission_test MOUNTPOINT DEVICE SIZE
	MOUNTPOINT is a BFS volume on DEVICE that the test may change; the
	volume is smaller than SIZE bytes and the device at least that large.
	Must be run as root (see bfs_ioctl_permission_test.sh, which makes such
	a volume). A child with the user and group ID 1000 tries each ioctl,
	and they have to fail with EPERM and change nothing; then root does the
	same, and they have to work.
	Exits with 0 on success, 1 on failure, 2 if the test could not run.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include "bfs_control.h"


static const char* sMountPoint;
static uint8 sBootBlockBytes[4];
static uint64 sSize;
static int sFailures;

/* where in the super block the bytes are that the boot block ioctl is tried
   with; the super block is at offset 512 of the device */
#define UPDATE_OFFSET	500


static uint64
volume_size(void)
{
	struct statvfs info;
	if (statvfs(sMountPoint, &info) != 0)
		return 0;
	return (uint64)info.f_blocks * info.f_frsize;
}


static void
expect(const char* what, int result, int error, bool allowed)
{
	bool ok = allowed ? result == 0 : result != 0 && error == EPERM;
	printf("%s %s: %s\n", ok ? "ok  " : "FAIL", what,
		result == 0 ? "done" : strerror(error));
	if (!ok)
		sFailures++;
}


/*!	Tries the ioctls. Returns the number of unexpected results. */
static int
try_ioctls(bool allowed)
{
	const char* who = allowed ? "root" : "user 1000";
	char what[128];
	struct check_control control;
	struct update_boot_block update;
	uint64 before, after, size;
	int result, error;

	int fd = open(sMountPoint, O_RDONLY);
	if (fd < 0) {
		printf("FAIL %s cannot open %s: %s\n", who, sMountPoint,
			strerror(errno));
		return 1;
	}
	sFailures = 0;

	memset(&control, 0, sizeof(control));
	control.magic = BFS_IOCTL_CHECK_MAGIC;
	result = ioctl(fd, BFS_IOCTL_START_CHECKING, &control, sizeof(control));
	error = errno;
	snprintf(what, sizeof(what), "%s, BFS_IOCTL_START_CHECKING", who);
	expect(what, result, error, allowed);
	bool checking = result == 0;

	if (checking || !allowed) {
		result = ioctl(fd, BFS_IOCTL_CHECK_NEXT_NODE, &control,
			sizeof(control));
		error = errno;
		snprintf(what, sizeof(what), "%s, BFS_IOCTL_CHECK_NEXT_NODE", who);
		expect(what, result, error, allowed);

		result = ioctl(fd, BFS_IOCTL_STOP_CHECKING, &control,
			sizeof(control));
		error = errno;
		snprintf(what, sizeof(what), "%s, BFS_IOCTL_STOP_CHECKING", who);
		expect(what, result, error, allowed);
	}

	// the bytes that are there already
	update.offset = UPDATE_OFFSET;
	update.data = sBootBlockBytes;
	update.length = sizeof(sBootBlockBytes);
	result = ioctl(fd, BFS_IOCTL_UPDATE_BOOT_BLOCK, &update, sizeof(update));
	error = errno;
	snprintf(what, sizeof(what), "%s, BFS_IOCTL_UPDATE_BOOT_BLOCK", who);
	expect(what, result, error, allowed);

	before = volume_size();
	size = sSize;
	result = ioctl(fd, BFS_IOCTL_RESIZE, &size, sizeof(size));
	error = errno;
	after = volume_size();
	snprintf(what, sizeof(what), "%s, BFS_IOCTL_RESIZE to %" B_PRIu64, who,
		sSize);
	expect(what, result, error, allowed);
	printf("%s the volume had %" B_PRIu64 " bytes and has %" B_PRIu64 "\n",
		(after > before) == allowed ? "ok  " : "FAIL", before, after);
	if ((after > before) != allowed)
		sFailures++;

	close(fd);
	return sFailures;
}


int
main(int argc, char** argv)
{
	int device, status, failures;
	pid_t child;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 4 || geteuid() != 0) {
		fprintf(stderr, "usage: %s MOUNTPOINT DEVICE SIZE (as root)\n",
			argv[0]);
		return 2;
	}
	sMountPoint = argv[1];
	sSize = strtoull(argv[3], NULL, 0);

	device = open(argv[2], O_RDONLY);
	if (device < 0 || pread(device, sBootBlockBytes, sizeof(sBootBlockBytes),
			512 + UPDATE_OFFSET) != (ssize_t)sizeof(sBootBlockBytes)) {
		fprintf(stderr, "cannot read %s: %s\n", argv[2], strerror(errno));
		return 2;
	}
	close(device);

	if (volume_size() == 0 || volume_size() >= sSize) {
		fprintf(stderr, "%s has %" B_PRIu64 " bytes, it has to be smaller "
			"than %" B_PRIu64 "\n", sMountPoint, volume_size(), sSize);
		return 2;
	}

	child = fork();
	if (child < 0)
		return 2;
	if (child == 0) {
		if (setgid(1000) != 0 || setuid(1000) != 0 || geteuid() == 0) {
			printf("FAIL cannot become user 1000: %s\n", strerror(errno));
			_exit(100);
		}
		_exit(try_ioctls(false));
	}
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
		printf("FAIL the child did not exit\n");
		return 1;
	}
	if (WEXITSTATUS(status) == 100)
		return 2;
	failures = WEXITSTATUS(status);

	failures += try_ioctls(true);

	printf(failures == 0 ? "PASS\n" : "FAIL: %d checks failed\n", failures);
	return failures == 0 ? 0 : 1;
}

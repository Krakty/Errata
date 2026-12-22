/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Mounts a FAT and a BFS volume and unmounts them again at once with the
	unmount tool. Right after a volume is mounted, Tracker opens its root and
	trash directories for a moment, and an unmount at that time failed with
	"Device/File/Resource busy": about half the time for FAT.

	Usage: unmount_after_mount_test [rounds=10]
	Needs diskimage and mkfs; works in the current directory.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static int
test(const char* fs, int rounds)
{
	char cwd[1024];
	char image[1100];
	char mountPoint[1100];
	char command[4096];
	char device[256] = {0};

	if (getcwd(cwd, sizeof(cwd)) == NULL)
		return -1;
	snprintf(image, sizeof(image), "%s/unmount_after_mount_%s.img", cwd, fs);
	snprintf(mountPoint, sizeof(mountPoint), "%s/unmount_after_mount.mnt",
		cwd);

	snprintf(command, sizeof(command), "dd if=/dev/zero of=%s bs=1M count=64"
		" 2>/dev/null", image);
	if (system(command) != 0)
		return -1;
	snprintf(command, sizeof(command),
		"diskimage register %s | grep -o '/dev/[^ \"]*raw'", image);
	FILE* pipe = popen(command, "r");
	if (pipe == NULL || fgets(device, sizeof(device), pipe) == NULL)
		return -1;
	pclose(pipe);
	device[strcspn(device, "\n")] = '\0';

	snprintf(command, sizeof(command), "mkfs -q -t %s %s Unmount%s"
		" > /dev/null 2>&1", fs, device, fs);
	if (system(command) != 0)
		return -1;
	mkdir(mountPoint, 0755);

	int failures = 0;
	for (int round = 0; round < rounds; round++) {
		snprintf(command, sizeof(command), "mount -t %s %s %s", fs, device,
			mountPoint);
		if (system(command) != 0)
			return -1;
		snprintf(command, sizeof(command), "unmount %s", mountPoint);
		if (system(command) != 0) {
			failures++;
			// get it unmounted for the next round
			snprintf(command, sizeof(command), "while ! unmount %s"
				" 2>/dev/null; do sleep 0.1; done", mountPoint);
			system(command);
		}
	}

	snprintf(command, sizeof(command), "diskimage unregister %s > /dev/null",
		image);
	system(command);
	unlink(image);
	rmdir(mountPoint);

	printf("%s: %d of %d unmounts right after mounting failed\n", fs,
		failures, rounds);
	return failures;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 10;
	int fat = test("fat", rounds);
	int bfs = test("bfs", rounds);
	if (fat < 0 || bfs < 0) {
		printf("FAIL: could not set up the volumes\n");
		return 2;
	}
	if (fat + bfs != 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}

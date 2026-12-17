/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A file disk device with a mounted volume on it must not be unregistered:
	"diskimage unregister" must fail, and the volume must stay usable and
	unmount cleanly. Unregistering used to succeed and took the device away
	from under the mounted volume, which could then not be unmounted.
	Neither while someone has the device open: unregistering it took it
	away from under the open descriptor too.

	Usage: file_disk_device_busy_test
	Needs diskimage and mkfs; works in the current directory.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fs_volume.h>


static const char* kImage = "file_disk_device_busy_test.img";
static const char* kMount = "file_disk_device_busy_test.mnt";
static const char* kData = "data that must survive";


static int
read_back(const char* path)
{
	char buffer[64] = {0};
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
	close(fd);
	return length == (ssize_t)strlen(kData) && strcmp(buffer, kData) == 0;
}


int
main()
{
	char cwd[1024];
	char command[3000];
	char device[256] = {0};
	if (getcwd(cwd, sizeof(cwd)) == NULL)
		return 2;

	snprintf(command, sizeof(command), "dd if=/dev/zero of=%s bs=1M count=16"
		" 2>/dev/null", kImage);
	if (system(command) != 0)
		return 2;

	snprintf(command, sizeof(command), "diskimage register %s/%s"
		" | grep -o '/dev/[^ \"]*raw'", cwd, kImage);
	FILE* pipe = popen(command, "r");
	if (pipe == NULL || fgets(device, sizeof(device), pipe) == NULL) {
		printf("FAIL: diskimage register\n");
		return 2;
	}
	pclose(pipe);
	device[strcspn(device, "\n")] = '\0';

	int failures = 0;

	// unregistering while the device is open must fail
	{
		int deviceFD = open(device, O_RDONLY);
		if (deviceFD < 0) {
			printf("FAIL: opening %s: %s\n", device, strerror(errno));
			return 2;
		}
		snprintf(command, sizeof(command), "diskimage unregister %s/%s",
			cwd, kImage);
		int status = system(command);
		printf("unregister while open: %s\n",
			status != 0 ? "refused" : "succeeded");
		char buffer[512];
		if (status == 0) {
			failures++;
			close(deviceFD);
			// register it again for the rest of the test
			snprintf(command, sizeof(command), "diskimage register %s/%s"
				" | grep -o '/dev/[^ \"]*raw'", cwd, kImage);
			FILE* again = popen(command, "r");
			if (again == NULL || fgets(device, sizeof(device), again) == NULL)
				return 2;
			pclose(again);
			device[strcspn(device, "\n")] = '\0';
		} else {
			if (pread(deviceFD, buffer, sizeof(buffer), 0) != sizeof(buffer)) {
				printf("the open device cannot be read\n");
				failures++;
			}
			close(deviceFD);
		}
	}

	snprintf(command, sizeof(command), "mkfs -q -t bfs %s busytest"
		" > /dev/null 2>&1", device);
	if (system(command) != 0) {
		printf("FAIL: mkfs\n");
		return 2;
	}
	mkdir(kMount, 0755);
	if (fs_mount_volume(kMount, device, "bfs", 0, NULL) < 0) {
		printf("FAIL: mount: %s\n", strerror(errno));
		return 2;
	}

	char file[1200];
	snprintf(file, sizeof(file), "%s/file", kMount);
	int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0 || write(fd, kData, strlen(kData)) != (ssize_t)strlen(kData)) {
		printf("FAIL: writing %s\n", file);
		return 2;
	}
	close(fd);

	// unregistering while mounted must fail
	snprintf(command, sizeof(command), "diskimage unregister %s/%s",
		cwd, kImage);
	int status = system(command);
	printf("unregister while mounted: %s\n",
		status != 0 ? "refused" : "succeeded");
	if (status == 0)
		failures++;

	struct stat st;
	if (stat(device, &st) != 0) {
		printf("%s is gone\n", device);
		failures++;
	}

	if (!read_back(file)) {
		printf("the file on the volume cannot be read back\n");
		failures++;
	} else
		printf("the file on the volume reads back\n");

	if (fs_unmount_volume(kMount, 0) != 0) {
		printf("unmount failed: %s\n", strerror(errno));
		failures++;
	} else
		printf("unmounted\n");

	// now it may go
	status = system(command);
	printf("unregister after unmounting: %s\n",
		status == 0 ? "succeeded" : "failed");
	if (status != 0)
		failures++;

	// the data must have made it into the image
	snprintf(command, sizeof(command), "diskimage register %s/%s"
		" | grep -o '/dev/[^ \"]*raw'", cwd, kImage);
	pipe = popen(command, "r");
	if (pipe != NULL && fgets(device, sizeof(device), pipe) != NULL) {
		device[strcspn(device, "\n")] = '\0';
		if (fs_mount_volume(kMount, device, "bfs", B_MOUNT_READ_ONLY, NULL)
				>= 0) {
			int ok = read_back(file);
			printf("after registering again: the file %s\n",
				ok ? "is intact" : "is lost");
			if (!ok)
				failures++;
			fs_unmount_volume(kMount, 0);
		} else {
			printf("after registering again: cannot mount\n");
			failures++;
		}
		snprintf(command, sizeof(command), "diskimage unregister %s/%s"
			" > /dev/null", cwd, kImage);
		system(command);
	}
	if (pipe != NULL)
		pclose(pipe);

	rmdir(kMount);
	unlink(kImage);

	if (failures != 0) {
		printf("FAIL: %d\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Registers a file as a disk device and unregisters it again: its
	directory in /dev/disk/virtual/files must go with it. It stayed behind,
	and could not be removed either (#16042).

	Usage: file_disk_device_dir_test [rounds]
	Needs diskimage; creates a small image in the current directory.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static int
output(char* buffer, size_t size, const char* command)
{
	FILE* pipe = popen(command, "r");
	if (pipe == NULL)
		return -1;
	buffer[0] = '\0';
	if (fgets(buffer, size, pipe) != NULL)
		buffer[strcspn(buffer, "\n")] = '\0';
	return pclose(pipe);
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3;
	const char* image = "file_disk_device_dir_test.img";

	if (system("dd if=/dev/zero of=file_disk_device_dir_test.img bs=1M"
			" count=4 2>/dev/null") != 0) {
		printf("FAIL: could not create the image\n");
		return 1;
	}

	char cwd[1024];
	if (getcwd(cwd, sizeof(cwd)) == NULL)
		return 1;

	int failures = 0;
	for (int round = 1; round <= rounds; round++) {
		char command[2200];
		char device[256];
		snprintf(command, sizeof(command),
			"diskimage register %s/%s | grep -o '/dev/[^ \"]*raw'", cwd,
			image);
		output(device, sizeof(device), command);
		char* raw = strstr(device, "/raw");
		if (raw == NULL) {
			printf("FAIL: diskimage register\n");
			return 1;
		}
		*raw = '\0';
			// the device's directory

		struct stat st;
		if (stat(device, &st) != 0) {
			printf("FAIL: %s does not exist after registering\n", device);
			return 1;
		}

		snprintf(command, sizeof(command),
			"diskimage unregister %s/%s > /dev/null", cwd, image);
		if (system(command) != 0) {
			printf("FAIL: diskimage unregister\n");
			return 1;
		}

		if (stat(device, &st) == 0) {
			printf("round %d: %s is still there\n", round, device);
			failures++;
		} else
			printf("round %d: %s is gone\n", round, device);
	}

	unlink(image);
	if (failures != 0) {
		printf("FAIL: %d of %d rounds\n", failures, rounds);
		return 1;
	}
	printf("PASS\n");
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Repairs a BFS volume with checkfs while the volume is written to, then
	checks it again without repairing: the second check must find nothing.

	checkfs writes its own output to a file on the volume it repairs, as
	"checkfs /Build > /Build/checkfs.log" does, and another process writes
	files at the same time. Before the fix, the repair wrote back the bitmap
	it built while walking the volume, so blocks allocated during the walk,
	like those of the output file, were marked free while in use.

	Usage: bfs_checkfs_concurrent_test <device> <mount-point> [files] [rounds]
	The device is initialized: everything on it is lost.
*/


#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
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
writer(void)
{
	char path[1024];
	char buffer[16384];
	memset(buffer, 'w', sizeof(buffer));
	for (int i = 0;; i++) {
		snprintf(path, sizeof(path), "%s/writer/%d", sMount, i % 200);
		int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			continue;
		for (int j = 0; j < 1 + i % 8; j++)
			write(fd, buffer, sizeof(buffer));
		close(fd);
		if (i % 3 == 0)
			unlink(path);
	}
}


/*!	Runs "checkfs -c" and returns the number of kinds of block problems it
	reports.
*/
static int
check_only(int round)
{
	char command[2048];
	snprintf(command, sizeof(command), "checkfs -c %s 2>&1", sMount);
	FILE* output = popen(command, "r");
	if (output == NULL)
		return -1;

	static const char* kProblems[] = {
		"blocks not allocated", "blocks already set", "blocks could be freed"
	};
	int problems = 0;
	char line[1024];
	while (fgets(line, sizeof(line), output) != NULL) {
		for (size_t i = 0; i < sizeof(kProblems) / sizeof(kProblems[0]); i++) {
			if (strstr(line, kProblems[i]) == NULL)
				continue;
			// the count is printed unsigned, a negative one is huge
			if ((long long)strtoull(line, NULL, 10) != 0) {
				printf("round %d: checkfs -c: %s", round, line);
				problems++;
			}
		}
	}
	pclose(output);
	return problems;
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <device> <mount-point> [files] [rounds]\n",
			argv[0]);
		return 2;
	}
	sDevice = argv[1];
	sMount = argv[2];
	int files = argc > 3 ? atoi(argv[3]) : 20000;
	int rounds = argc > 4 ? atoi(argv[4]) : 3;
	setvbuf(stdout, NULL, _IOLBF, 0);

	char command[4096];
	snprintf(command, sizeof(command), "unmount %s 2>/dev/null;"
		" echo yes | mkfs -t bfs %s CheckConcurrent > /dev/null 2>&1"
		" && mkdir -p %s && mount -t bfs %s %s && mkdir %s/files %s/writer",
		sMount, sDevice, sMount, sDevice, sMount, sMount, sMount);
	if (run(command) != 0)
		return 1;

	// many small files, so that checkfs prints a lot of progress
	for (int i = 0; i < files; i++) {
		char path[1024];
		snprintf(path, sizeof(path), "%s/files/%d", sMount, i);
		int fd = open(path, O_WRONLY | O_CREAT, 0644);
		if (fd < 0) {
			perror(path);
			return 1;
		}
		write(fd, path, strlen(path));
		close(fd);
	}
	sync();

	int failures = 0;
	for (int round = 1; round <= rounds; round++) {
		pid_t child = fork();
		if (child == 0) {
			writer();
			_exit(0);
		}

		// repair, with the output on the volume
		snprintf(command, sizeof(command),
			"checkfs %s > %s/checkfs-%d.log 2>&1", sMount, sMount, round);
		system(command);

		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		sync();

		struct stat st;
		snprintf(command, sizeof(command), "%s/checkfs-%d.log", sMount, round);
		if (stat(command, &st) == 0) {
			printf("round %d: repair output %lld bytes\n", round,
				(long long)st.st_size);
		}

		int problems = check_only(round);
		printf("round %d: check after the repair: %d kinds of problems\n", round,
			problems);
		if (problems != 0)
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

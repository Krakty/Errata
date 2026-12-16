/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */

/*	More children exit than the kernel's soft limit of death entries
	(MAX_DEAD_CHILDREN) before the parent waits for them. Every one of them
	must still be waitable; ninja -j48 hit "waitpid: No child process" when
	the oldest entries were dropped.
*/


#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


#define CHILD_COUNT 100


int
main()
{
	pid_t children[CHILD_COUNT];
	for (int i = 0; i < CHILD_COUNT; i++) {
		children[i] = fork();
		if (children[i] < 0) {
			printf("FAIL: fork: %s\n", strerror(errno));
			return 1;
		}
		if (children[i] == 0)
			_exit(i % 128);
	}

	// let all of them exit before waiting
	sleep(2);

	int failures = 0;
	for (int i = 0; i < CHILD_COUNT; i++) {
		int status;
		if (waitpid(children[i], &status, 0) != children[i]) {
			if (failures++ == 0) {
				printf("FAIL: waitpid for child %d: %s\n", i,
					strerror(errno));
			}
		} else if (!WIFEXITED(status) || WEXITSTATUS(status) != i % 128) {
			printf("FAIL: child %d: wrong status %#x\n", i, status);
			failures++;
		}
	}

	if (failures != 0) {
		printf("%d of %d children could not be waited for\n", failures,
			CHILD_COUNT);
		return 1;
	}
	printf("all %d children waited for\n", CHILD_COUNT);
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*	More children exit than the kernel's soft limit of death entries
	(MAX_DEAD_CHILDREN) before the parent waits for them. Every one of them
	must still be waitable, by its pid and with waitpid(-1); ninja -j48 hit
	"waitpid: No child process" when the oldest entries were dropped.

	A parent that ignores SIGCHLD does not get any: waitpid() waits for
	all of its children and then fails with ECHILD.

	Prints PASS and exits with status 0.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


#define CHILD_COUNT 100


static int
fork_children(pid_t* children)
{
	for (int i = 0; i < CHILD_COUNT; i++) {
		children[i] = fork();
		if (children[i] < 0) {
			printf("FAIL: fork: %s\n", strerror(errno));
			return -1;
		}
		if (children[i] == 0)
			_exit(i % 128);
	}

	// let all of them exit before waiting
	sleep(2);
	return 0;
}


static int
wait_by_pid()
{
	pid_t children[CHILD_COUNT];
	if (fork_children(children) != 0)
		return 1;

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
	}
	return failures;
}


static int
wait_for_any()
{
	pid_t children[CHILD_COUNT];
	if (fork_children(children) != 0)
		return 1;

	int reaped = 0;
	for (;;) {
		int status;
		pid_t pid = waitpid(-1, &status, 0);
		if (pid < 0)
			break;
		for (int i = 0; i < CHILD_COUNT; i++) {
			if (children[i] == pid) {
				children[i] = 0;
				reaped++;
				break;
			}
		}
	}

	if (errno != ECHILD || reaped != CHILD_COUNT) {
		printf("FAIL: waitpid(-1) reaped %d of %d children, then: %s\n",
			reaped, CHILD_COUNT, strerror(errno));
		return 1;
	}
	return 0;
}


static int
ignore_children()
{
	signal(SIGCHLD, SIG_IGN);

	pid_t children[CHILD_COUNT];
	int result = fork_children(children);
	if (result == 0) {
		int status;
		if (waitpid(-1, &status, 0) != -1 || errno != ECHILD) {
			printf("FAIL: waitpid(-1) with SIGCHLD ignored did not fail "
				"with ECHILD\n");
			result = 1;
		}
	}

	signal(SIGCHLD, SIG_DFL);
	return result;
}


int
main()
{
	int failures = wait_by_pid();
	failures += wait_for_any();
	failures += ignore_children();

	if (failures != 0)
		return 1;
	printf("PASS: all %d children waited for, by pid and with waitpid(-1); "
		"none with SIGCHLD ignored\n", CHILD_COUNT);
	return 0;
}

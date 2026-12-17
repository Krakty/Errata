/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * getpriority() returns each nice value setpriority() set, for 0 and the
 * process's own ID, and setpriority() works on another process too.
 */


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>


int
main()
{
	int failures = 0;

	for (int nice = -20; nice <= 19; nice++) {
		if (setpriority(PRIO_PROCESS, 0, nice) != 0) {
			printf("FAIL: setpriority(%d): %s\n", nice, strerror(errno));
			failures++;
			continue;
		}
		errno = 0;
		int self = getpriority(PRIO_PROCESS, 0);
		int byID = getpriority(PRIO_PROCESS, getpid());
		if (self != nice || byID != nice || errno != 0) {
			printf("FAIL: set %d, got %d (0), %d (own ID)\n", nice, self,
				byID);
			failures++;
		}
	}
	printf("%s: nice values -20 to 19 read back\n",
		failures == 0 ? "PASS" : "FAIL");

	setpriority(PRIO_PROCESS, 0, 0);

	// another process
	pid_t child = fork();
	if (child == 0) {
		pause();
		_exit(0);
	}
	int before = getpriority(PRIO_PROCESS, child);
	int result = setpriority(PRIO_PROCESS, child, 10);
	int after = getpriority(PRIO_PROCESS, child);
	int ok = result == 0 && after > before && after >= 5;
	printf("%s: setpriority() of a child to 10: %d before, %d after\n",
		ok ? "PASS" : "FAIL", before, after);
	if (!ok)
		failures++;
	errno = 0;
	ok = getpriority(PRIO_PROCESS, 0) == 0 && errno == 0;
	printf("%s: own priority unchanged by that\n", ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);

	errno = 0;
	ok = setpriority(PRIO_PROCESS, child, 5) != 0 && errno == ESRCH;
	printf("%s: setpriority() of a gone process fails with ESRCH\n",
		ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;

	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

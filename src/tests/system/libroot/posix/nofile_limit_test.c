/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * setrlimit(RLIMIT_NOFILE) takes a lower hard limit: it is reported by
 * getrlimit(), inherited by children, the soft limit cannot go above it,
 * and only root can raise it again.
 */


#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


int
main()
{
	struct rlimit limit;
	getrlimit(RLIMIT_NOFILE, &limit);
	if (limit.rlim_max >= 1024) {
		// Start small, then grow by specifying a high descriptor.
		// The poll count is limited by the soft limit,
		// even before the table has grown to that size.
		limit.rlim_cur = 64;
		check(setrlimit(RLIMIT_NOFILE, &limit) == 0, "shrink to 64 slots");
		limit.rlim_cur = 1024;
		check(setrlimit(RLIMIT_NOFILE, &limit) == 0, "raise the soft limit");
		struct pollfd fds[128];
		for (int i = 0; i < 128; i++) {
			fds[i].fd = -1;
			fds[i].events = POLLIN;
		}
		check(poll(fds, 128, 0) == 0, "poll up to the soft limit");

		int fd = open("/dev/null", O_RDONLY);
		int copy = fcntl(fd, F_DUPFD_CLOEXEC, 300);
		check(copy == 300, "F_DUPFD beyond the initial table");
		check(dup2(fd, 1023) == 1023, "dup2 at the last slot");
		check(fcntl(copy, F_GETFD) == FD_CLOEXEC, "growth preserves FD_CLOEXEC");
		check(dup2(fd, 1024) == -1 && errno == EBADF, "dup2 beyond the limit");
		limit.rlim_cur = 64;
		check(setrlimit(RLIMIT_NOFILE, &limit) != 0, "cannot drop live slots");
		getrlimit(RLIMIT_NOFILE, &limit);
		check(limit.rlim_cur == 1024, "failed shrink leaves the limit alone");
		close(1023);
		close(copy);
		close(fd);
	}

	limit.rlim_cur = 64;
	limit.rlim_max = 64;
	int result = setrlimit(RLIMIT_NOFILE, &limit);
	check(result == 0, "lowering the hard limit to 64");
	if (result != 0) {
		printf("  setrlimit(): %s\n", strerror(errno));
		return 1;
	}

	memset(&limit, 0, sizeof(limit));
	getrlimit(RLIMIT_NOFILE, &limit);
	check(limit.rlim_cur == 64 && limit.rlim_max == 64,
		"getrlimit() reports 64/64");

	// fds up to the limit, then EMFILE
	int lastFD = -1;
	errno = 0;
	for (;;) {
		int fd = open("/dev/null", O_RDONLY);
		if (fd < 0)
			break;
		lastFD = fd;
	}
	check(errno == EMFILE && lastFD == 63,
		"open() fails with EMFILE at the limit");
	for (int fd = 3; fd <= lastFD; fd++)
		close(fd);

	limit.rlim_cur = 128;
	limit.rlim_max = 64;
	errno = 0;
	check(setrlimit(RLIMIT_NOFILE, &limit) != 0 && errno == EINVAL,
		"a soft limit above the hard limit is EINVAL");

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		int failures = 0;
		struct rlimit childLimit;
		getrlimit(RLIMIT_NOFILE, &childLimit);
		if (childLimit.rlim_max != 64)
			failures++;
		printf("%s: a child inherits the hard limit (%d)\n",
			childLimit.rlim_max == 64 ? "PASS" : "FAIL",
			(int)childLimit.rlim_max);

		if (getuid() == 0 && setgid(65534) == 0 && setuid(65534) == 0) {
			childLimit.rlim_cur = 128;
			childLimit.rlim_max = 128;
			errno = 0;
			int raised = setrlimit(RLIMIT_NOFILE, &childLimit);
			if (raised == 0 || errno != EPERM)
				failures++;
			printf("%s: a user that is not root cannot raise it (%s)\n",
				raised != 0 && errno == EPERM ? "PASS" : "FAIL",
				raised == 0 ? "raised" : strerror(errno));
		}
		fflush(stdout);
		_exit(failures);
	}
	int status;
	waitpid(child, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		sFailures++;

	if (getuid() == 0) {
		limit.rlim_cur = 128;
		limit.rlim_max = 128;
		check(setrlimit(RLIMIT_NOFILE, &limit) == 0, "root can raise it");
	}

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

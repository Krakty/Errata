/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	POSIX record locks of a process replace each other in the range of the
	new lock (Haiku ticket #20225, which breaks SQLite's WAL mode), and
	unlocking the middle of a lock keeps both ends locked.
	A child process probes the locks the parent holds.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static int sFailures = 0;


static int
set_lock(int fd, short type, off_t start, off_t length)
{
	struct flock lock;
	memset(&lock, 0, sizeof(lock));
	lock.l_type = type;
	lock.l_whence = SEEK_SET;
	lock.l_start = start;
	lock.l_len = length;
	return fcntl(fd, F_SETLK, &lock);
}


/*!	Runs in a child: returns 1 if it could take a lock of \a type on the
	range, 0 if not, 2 on error.
*/
static int
child_can_lock(const char* path, short type, off_t start, off_t length)
{
	pid_t child = fork();
	if (child < 0)
		return 2;
	if (child == 0) {
		int fd = open(path, O_RDWR);
		if (fd < 0)
			_exit(2);
		if (set_lock(fd, type, start, length) == 0)
			_exit(1);
		_exit(errno == EAGAIN || errno == EACCES ? 0 : 2);
	}

	int status;
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return 2;
	return WEXITSTATUS(status);
}


static void
check(const char* name, int result, int expected)
{
	bool ok = result == expected;
	printf("%s: %s (child %s)\n", ok ? "PASS" : "FAIL", name,
		result == 1 ? "got the lock" : result == 0 ? "was refused" : "failed");
	if (!ok)
		sFailures++;
}


int
main()
{
	char path[] = "advisory-lock-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		perror("mkstemp");
		return 2;
	}
	if (write(fd, "0123456789", 10) != 10)
		return 2;

	// the ticket: write lock, then downgrade to a read lock
	if (set_lock(fd, F_WRLCK, 0, 10) != 0 || set_lock(fd, F_RDLCK, 0, 10) != 0) {
		perror("fcntl");
		return 2;
	}
	check("downgraded lock allows another reader",
		child_can_lock(path, F_RDLCK, 0, 10), 1);
	check("downgraded lock still refuses a writer",
		child_can_lock(path, F_WRLCK, 0, 10), 0);

	// upgrade the read lock to a write lock again
	if (set_lock(fd, F_WRLCK, 0, 10) != 0) {
		perror("fcntl upgrade");
		return 2;
	}
	check("upgraded lock refuses a reader",
		child_can_lock(path, F_RDLCK, 0, 10), 0);

	// downgrade part of the range only
	if (set_lock(fd, F_RDLCK, 2, 3) != 0) {
		perror("fcntl partial");
		return 2;
	}
	check("partially downgraded range allows a reader",
		child_can_lock(path, F_RDLCK, 2, 3), 1);
	check("rest of the write lock still refuses a reader",
		child_can_lock(path, F_RDLCK, 6, 2), 0);

	// unlock the middle of a lock: both ends stay locked
	set_lock(fd, F_UNLCK, 0, 0);
	if (set_lock(fd, F_WRLCK, 0, 100) != 0 || set_lock(fd, F_UNLCK, 40, 20) != 0) {
		perror("fcntl split");
		return 2;
	}
	check("unlocked middle is free", child_can_lock(path, F_WRLCK, 40, 20), 1);
	check("start stays locked", child_can_lock(path, F_WRLCK, 10, 10), 0);
	check("end stays locked", child_can_lock(path, F_WRLCK, 80, 10), 0);

	set_lock(fd, F_UNLCK, 0, 0);
	check("all unlocked", child_can_lock(path, F_WRLCK, 0, 0), 1);

	close(fd);
	unlink(path);
	printf("%d failures\n", sFailures);
	return sFailures != 0;
}

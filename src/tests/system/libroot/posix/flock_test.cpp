/*
 * Copyright 2005, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


/*!	fcntl() record locks (F_SETLK, F_SETLKW, F_GETLK).

	Record locks belong to the process: a process never conflicts with its
	own locks, a new lock replaces what it holds in the range. So everything
	that has to be refused or has to wait is tried by a child process.
	Prints one line per check; the exit status is 0 when all of them passed.
*/


#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* const kFile = "/etc/passwd";
static const int kDeadlineSeconds = 30;


static bool
is_lock_conflict(int error)
{
	// POSIX allows both
	return error == EAGAIN || error == EACCES;
}


/*!	Waits for the child and returns its exit status, or -1 if it did not
	exit normally before the deadline.
*/
static int
wait_for_child(pid_t child)
{
	int status = 0;
	for (int i = 0; i < kDeadlineSeconds * 100; i++) {
		pid_t result = waitpid(child, &status, WNOHANG);
		if (result == child)
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		if (result < 0 && errno != EINTR)
			return -1;
		snooze(10000);
	}

	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	fprintf(stderr, "child did not finish in %d s\n", kDeadlineSeconds);
	return -1;
}


/*!	In a child process: an exclusive lock on a region the parent has locked
	must be refused, and F_GETLK must name the parent as the holder.
*/
static int
try_conflicting_lock(pid_t parent)
{
	int fd = open(kFile, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "4. could not open file: %s\n", strerror(errno));
		return 1;
	}

	struct flock flock = {
		F_WRLCK,
		SEEK_SET,
		80,
		42,
		0
	};

	if (fcntl(fd, F_SETLK, &flock) == 0) {
		fprintf(stderr, "4. Could lock file exclusively on locked region!\n");
		return 1;
	}
	if (!is_lock_conflict(errno)) {
		fprintf(stderr, "4. Wrong error for a locked region: %s\n",
			strerror(errno));
		return 1;
	}
	puts("test 4 passed.");

	if (fcntl(fd, F_GETLK, &flock) != 0) {
		fprintf(stderr, "4a. F_GETLK failed: %s\n", strerror(errno));
		return 1;
	}
	if (flock.l_type != F_WRLCK || flock.l_pid != parent) {
		fprintf(stderr, "4a. F_GETLK: type %d of process %d, expected the "
			"write lock of process %d\n", (int)flock.l_type,
			(int)flock.l_pid, (int)parent);
		return 1;
	}
	puts("test 4a passed.");
	fflush(stdout);
	return 0;
}


/*!	In a child process: a shared lock on a region the parent has locked
	exclusively is refused; F_SETLKW gets it once the parent unlocks.
	Writes a byte to \a notifyFD before it starts to wait.
*/
static int
try_to_lock(int notifyFD)
{
	int fd = open(kFile, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "a. could not open file: %s\n", strerror(errno));
		return 1;
	}

	struct flock flock = {
		F_RDLCK,	// shared lock
		SEEK_SET,
		200,
		0,			// until the end of the file
		0
	};

	if (fcntl(fd, F_SETLK, &flock) == 0) {
		fprintf(stderr, "a. Could lock file!\n");
		return 1;
	}
	if (!is_lock_conflict(errno)) {
		fprintf(stderr, "a. Wrong error for a locked region: %s\n",
			strerror(errno));
		return 1;
	}
	puts("test a passed.");
	fflush(stdout);

	write(notifyFD, "", 1);

	// wait for lock to become free

	if (fcntl(fd, F_SETLKW, &flock) == -1) {
		fprintf(stderr, "b. Could not lock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test b passed.");

	flock.l_type = F_UNLCK;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "c. Could not unlock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test c passed.");

	fflush(stdout);
	return 0;
}


int
main(int argc, char **argv)
{
	int fd = open(kFile, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "could not open file: %s\n", strerror(errno));
		return 1;
	}

	struct flock flock = {
		F_WRLCK,	// exclusive lock
		SEEK_SET,	// lock whole file
		0,
		0,
		0
	};

	if (fcntl(fd, F_SETLK, &flock) == 0) {
		fprintf(stderr, "0. Could lock file exclusively without write access!\n");
		return 1;
	} else
		puts("test 0 passed.");

	flock.l_type = F_RDLCK;
		// shared locks should be allowed

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "1. Could not lock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 1 passed.");

	close(fd);

	fd = open(kFile, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "could not open file: %s\n", strerror(errno));
		return 1;
	}

	flock.l_type = F_WRLCK;
	flock.l_start = 100;
	flock.l_len = 42;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "2. Could not lock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 2 passed.");

	flock.l_start = 200;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "3. Could not lock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 3 passed.");

	// another process must not get a lock that overlaps ours
	fflush(stdout);
	pid_t parent = getpid();
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "4. fork: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0)
		_exit(try_conflicting_lock(parent));
	if (wait_for_child(child) != 0)
		return 1;

	flock.l_type = F_UNLCK;
	flock.l_start = 100;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "5. Could not unlock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 5 passed.");

	flock.l_type = F_WRLCK;
	flock.l_start = 80;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "6. Could not lock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 6 passed.");

	// our own locks do not conflict with each other: this one overlaps
	// the one at 80 and replaces that part of it
	flock.l_start = 100;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "6a. Could not lock a region this process has "
			"locked: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 6a passed.");

	int notify[2];
	if (pipe(notify) != 0) {
		fprintf(stderr, "pipe: %s\n", strerror(errno));
		return 1;
	}

	fflush(stdout);
	child = fork();
	if (child < 0) {
		fprintf(stderr, "Could not fork: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0) {
		close(notify[0]);
		_exit(try_to_lock(notify[1]));
	}
	close(notify[1]);

	// wait until the child is about to wait for the lock (or has failed)
	char buffer[1];
	if (read(notify[0], buffer, 1) != 1) {
		wait_for_child(child);
		return 1;
	}
	snooze(100000); // 0.1s

	flock.l_type = F_UNLCK;
	flock.l_start = 200;

	if (fcntl(fd, F_SETLK, &flock) == -1) {
		fprintf(stderr, "7. Could not unlock file: %s\n", strerror(errno));
		return 1;
	} else
		puts("test 7 passed.");

	fflush(stdout);
	if (wait_for_child(child) != 0)
		return 1;

	close(fd);
	return 0;
}

/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * readv() from a terminal returns what there is: it does not wait for more
 * once a buffer has got data, also if the data end exactly where one of the
 * buffers ends. Each buffer used to be a read of its own, which waited.
 * Devices that never make a reader wait still fill all buffers.
 *
 * A call that waits although it must not is ended by an alarm after
 * WAIT_SECONDS and counted as a failure.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>


#define WAIT_SECONDS	5

static int sChecks;
static int sFailures;
static volatile sig_atomic_t sAlarmed;


static void
alarm_handler(int)
{
	sAlarmed = 1;
}


static void
check(bool condition, const char* test, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s: %s (%ld, errno %s)\n", test, what, value,
		strerror(errno));
}


/* readv() that must not wait. Returns -2 if it did. */
static ssize_t
readv_now(int fd, const struct iovec* vecs, int count)
{
	sAlarmed = 0;
	alarm(WAIT_SECONDS);
	errno = 0;
	ssize_t result = readv(fd, vecs, count);
	int error = errno;
	alarm(0);
	errno = error;
	return sAlarmed ? -2 : result;
}


static void
put(int fd, const char* data, size_t length)
{
	if (write(fd, data, length) != (ssize_t)length) {
		perror("write");
		exit(2);
	}
}


/* Waits until the descriptor has something to read. */
static void
wait_readable(int fd)
{
	struct pollfd pollFD;
	pollFD.fd = fd;
	pollFD.events = POLLIN;
	pollFD.revents = 0;
	if (poll(&pollFD, 1, 10000) != 1) {
		printf("nothing arrived at the terminal\n");
		exit(2);
	}
}


static void
drain(int fd)
{
	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	char buffer[256];
	while (read(fd, buffer, sizeof(buffer)) > 0)
		;
	fcntl(fd, F_SETFL, flags);
}


/*	Data written to "from" arrive at "to"; "name" says which end reads. */
static void
test_direction(const char* name, int from, int to)
{
	char test[96];
	char a[4], b[4], c[4];
	struct iovec vecs[3];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;
	vecs[2].iov_base = c; vecs[2].iov_len = 4;

	snprintf(test, sizeof(test), "%s, 4 bytes for 4+4", name);
	put(from, "abcd", 4);
	wait_readable(to);
	memset(a, 0, 4);
	ssize_t result = readv_now(to, vecs, 2);
	check(result == 4 && memcmp(a, "abcd", 4) == 0, test, "returns 4 at once",
		result);
	drain(to);

	snprintf(test, sizeof(test), "%s, 8 bytes for 4+4+4", name);
	put(from, "abcdefgh", 8);
	wait_readable(to);
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(to, vecs, 3);
	check(result == 8 && memcmp(a, "abcd", 4) == 0
		&& memcmp(b, "efgh", 4) == 0, test, "returns 8 at once", result);
	drain(to);

	snprintf(test, sizeof(test), "%s, 6 bytes for 4+4", name);
	put(from, "abcdef", 6);
	wait_readable(to);
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(to, vecs, 2);
	check(result == 6 && memcmp(a, "abcd", 4) == 0 && memcmp(b, "ef", 2) == 0,
		test, "returns 6", result);
	drain(to);

	snprintf(test, sizeof(test), "%s, 12 bytes for 4+4+4", name);
	put(from, "abcdefghijkl", 12);
	wait_readable(to);
	memset(a, 0, 4); memset(b, 0, 4); memset(c, 0, 4);
	result = readv_now(to, vecs, 3);
	check(result == 12 && memcmp(a, "abcd", 4) == 0
		&& memcmp(b, "efgh", 4) == 0 && memcmp(c, "ijkl", 4) == 0, test,
		"returns 12", result);
	drain(to);

	snprintf(test, sizeof(test), "%s, non-blocking, 4 bytes for 4+4", name);
	int flags = fcntl(to, F_GETFL);
	fcntl(to, F_SETFL, flags | O_NONBLOCK);
	put(from, "abcd", 4);
	wait_readable(to);
	result = readv_now(to, vecs, 2);
	check(result == 4, test, "returns 4", result);
	errno = 0;
	result = readv_now(to, vecs, 2);
	check(result == -1 && errno == EAGAIN, test, "then fails with EAGAIN",
		result);
	fcntl(to, F_SETFL, flags);
}


static void
test_devices()
{
	char a[4], b[4], c[4];
	struct iovec vecs[3];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;
	vecs[2].iov_base = c; vecs[2].iov_len = 4;

	int fd = open("/dev/zero", O_RDONLY);
	memset(a, 1, 4); memset(b, 1, 4); memset(c, 1, 4);
	ssize_t result = readv_now(fd, vecs, 3);
	check(result == 12 && c[3] == 0, "/dev/zero, 4+4+4", "returns 12", result);
	close(fd);

	fd = open("/dev/random", O_RDONLY);
	result = readv_now(fd, vecs, 3);
	check(result == 12, "/dev/random, 4+4+4", "returns 12", result);
	close(fd);

	fd = open("/dev/null", O_RDONLY);
	result = readv_now(fd, vecs, 3);
	check(result == 0, "/dev/null, 4+4+4", "returns 0", result);
	close(fd);

	// a regular file
	char path[64];
	snprintf(path, sizeof(path), "/tmp/pty_readv_test.%d", (int)getpid());
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	unlink(path);
	put(fd, "abcdefghijklmnop", 16);
	lseek(fd, 0, SEEK_SET);
	memset(c, 0, 4);
	result = readv_now(fd, vecs, 3);
	check(result == 12 && memcmp(c, "ijkl", 4) == 0, "file, 4+4+4",
		"returns 12", result);
	result = readv_now(fd, vecs, 3);
	check(result == 4, "file, 4+4+4 at 4 bytes before the end", "returns 4",
		result);
	close(fd);
}


int
main()
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = alarm_handler;
		// no SA_RESTART: the alarm ends a readv() that waits
	sigaction(SIGALRM, &action, NULL);

	int master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) {
		perror("posix_openpt");
		return 2;
	}
	int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
	if (slave < 0) {
		perror("open slave");
		return 2;
	}

	// no line discipline: bytes are passed on as they are
	struct termios settings;
	tcgetattr(slave, &settings);
	cfmakeraw(&settings);
	settings.c_cc[VMIN] = 1;
	settings.c_cc[VTIME] = 0;
	tcsetattr(slave, TCSANOW, &settings);

	test_direction("slave, raw", master, slave);
	test_direction("master", slave, master);

	// lines: "abc\n" is 4 bytes
	settings.c_lflag |= ICANON;
	settings.c_cc[VEOF] = 4;
	tcsetattr(slave, TCSANOW, &settings);

	char a[4], b[4];
	struct iovec vecs[2];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;
	put(master, "abc\n", 4);
	wait_readable(slave);
	memset(a, 0, 4);
	ssize_t result = readv_now(slave, vecs, 2);
	check(result == 4 && memcmp(a, "abc\n", 4) == 0,
		"slave, lines, a line of 4 bytes for 4+4", "returns 4 at once",
		result);
	drain(slave);

	put(master, "abcde\n", 6);
	wait_readable(slave);
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(slave, vecs, 2);
	check(result == 6 && memcmp(a, "abcd", 4) == 0 && memcmp(b, "e\n", 2) == 0,
		"slave, lines, a line of 6 bytes for 4+4", "returns 6", result);

	close(slave);
	close(master);

	test_devices();

	printf("pty_readv_test: %d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

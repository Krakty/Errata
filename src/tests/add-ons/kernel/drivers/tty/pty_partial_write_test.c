/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * A write() to a pseudo terminal that can only take a part of the data returns
 * the length of that part, in both directions: as many bytes arrive at the
 * other end as the calls said they had written.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>


#define BLOCK	30000

static int sChecks;
static int sFailures;
static char sBuffer[BLOCK];


static void
check(int condition, const char* direction, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s: %s (%ld, errno %s)\n", direction, what, value,
		strerror(errno));
}


static long
drain(int fd)
{
	long total = 0;
	struct pollfd pollFD;
	pollFD.fd = fd;
	pollFD.events = POLLIN;
	while (poll(&pollFD, 1, 300) > 0) {
		ssize_t bytes = read(fd, sBuffer, sizeof(sBuffer));
		if (bytes <= 0)
			break;
		total += bytes;
	}
	return total;
}


static void
test_direction(int from, int to, const char* direction, char* edge)
{
	static const size_t kSizes[] = { 1, 100, 256, 257, 1000, 5000, BLOCK };
	ssize_t bytes;
	long arrived;
	int i;

	for (i = 0; i < (int)(sizeof(kSizes) / sizeof(kSizes[0])); i++) {
		long written = 0;
		int rounds = 0;
		memset(sBuffer, 'x', sizeof(sBuffer));
		do {
			errno = 0;
			bytes = write(from, sBuffer, kSizes[i]);
			if (bytes > 0)
				written += bytes;
		} while (bytes > 0 && ++rounds < 100000);
		check(bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
			direction, "ends with EAGAIN", (long)bytes);
		check(written > 0, direction, "something is written", written);
		arrived = drain(to);
		check(arrived == written, direction,
			"bytes that arrived without having been reported",
			arrived - written);
	}

	/* the buffer ends 600 bytes into what is to be written */
	memset(edge - 600, 'y', 600);
	errno = 0;
	bytes = write(from, edge - 600, 900);
	arrived = drain(to);
	check(arrived == (bytes < 0 ? 0 : bytes), direction,
		"an inaccessible end: what arrived is what was returned", arrived);
}


int
main(void)
{
	struct termios settings;
	long page = sysconf(_SC_PAGESIZE);
	char* memory;
	const char* name;
	int slave;
	int master = posix_openpt(O_RDWR | O_NOCTTY);

	if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0
		|| (name = ptsname(master)) == NULL
		|| (slave = open(name, O_RDWR | O_NOCTTY)) < 0) {
		perror("cannot open a pseudo terminal");
		return 2;
	}
	/* pass everything on as it is */
	if (tcgetattr(slave, &settings) != 0) {
		perror("tcgetattr()");
		return 2;
	}
	settings.c_iflag = 0;
	settings.c_oflag = 0;
	settings.c_lflag = 0;
	settings.c_cc[VMIN] = 1;
	settings.c_cc[VTIME] = 0;
	if (tcsetattr(slave, TCSANOW, &settings) != 0) {
		perror("tcsetattr()");
		return 2;
	}
	fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
	fcntl(slave, F_SETFL, fcntl(slave, F_GETFL) | O_NONBLOCK);

	memory = (char*)mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (memory == (char*)MAP_FAILED
		|| mprotect(memory + page, page, PROT_NONE) != 0) {
		perror("cannot set up the buffer");
		return 2;
	}

	test_direction(master, slave, "master to slave", memory + page);
	test_direction(slave, master, "slave to master", memory + page);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

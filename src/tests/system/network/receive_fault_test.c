/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * readv() and recvmsg() on a TCP and a UDP socket with an inaccessible buffer
 * fail with EFAULT, also if empty vectors come before it in the list. 0 would
 * mean the end of the stream, or an empty datagram.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>


static int sChecks;
static int sFailures;


static void
check(int condition, const char* type, const char* what, int empty,
	long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s, %d empty vectors: %s (%ld, errno %s)\n", type, empty,
		what, value, strerror(errno));
}


/* Two connected sockets on the loopback interface. */
static int
connected_pair(int type, int* fds)
{
	struct sockaddr_in address;
	socklen_t length = sizeof(address);
	int fd = socket(AF_INET, type, 0);

	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0
		|| getsockname(fd, (struct sockaddr*)&address, &length) != 0
		|| (type == SOCK_STREAM && listen(fd, 1) != 0))
		return -1;
	fds[0] = socket(AF_INET, type, 0);
	if (fds[0] < 0
		|| connect(fds[0], (struct sockaddr*)&address, sizeof(address)) != 0)
		return -1;
	fds[1] = type == SOCK_STREAM ? accept(fd, NULL, NULL) : fd;
	return fds[1] < 0 ? -1 : 0;
}


static void
test_type(const char* name, int type, char* bad)
{
	char data[50];
	char buffer[50];
	int empty;
	int useReadv;

	memset(data, 'x', sizeof(data));
	for (empty = 0; empty < 4; empty++) {
		for (useReadv = 0; useReadv < 2; useReadv++) {
			struct iovec vecs[5];
			struct msghdr message;
			struct pollfd pollFD;
			ssize_t bytes;
			int fds[2];
			int i;

			if (connected_pair(type, fds) != 0) {
				check(0, name, "setup", empty, -1);
				return;
			}
			for (i = 0; i < empty; i++) {
				vecs[i].iov_base = i % 2 == 0 ? NULL : buffer;
				vecs[i].iov_len = 0;
			}
			vecs[empty].iov_base = bad;
			vecs[empty].iov_len = sizeof(buffer);

			/* first with accessible memory: that has to work */
			for (i = 0; i < 2; i++) {
				if (i == 0)
					vecs[empty].iov_base = buffer;
				else
					vecs[empty].iov_base = bad;
				memset(buffer, 0, sizeof(buffer));
				bytes = send(fds[0], data, sizeof(data), 0);
				check(bytes == sizeof(data), name, "send()", empty,
					(long)bytes);
				pollFD.fd = fds[1];
				pollFD.events = POLLIN;
				check(poll(&pollFD, 1, 5000) == 1, name, "poll()", empty, 0);

				memset(&message, 0, sizeof(message));
				message.msg_iov = vecs;
				message.msg_iovlen = empty + 1;
				errno = 0;
				if (useReadv)
					bytes = readv(fds[1], vecs, empty + 1);
				else
					bytes = recvmsg(fds[1], &message, 0);
				if (i == 0) {
					check(bytes == sizeof(data)
						&& memcmp(buffer, data, sizeof(data)) == 0, name,
						"the data arrives", empty, (long)bytes);
				} else {
					check(bytes < 0 && errno == EFAULT, name,
						"fails with EFAULT", empty, (long)bytes);
				}
			}
			close(fds[0]);
			close(fds[1]);
		}
	}
}


int
main(void)
{
	char* bad = (char*)mmap(NULL, 65536, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (bad == (char*)MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	test_type("TCP", SOCK_STREAM, bad);
	test_type("UDP", SOCK_DGRAM, bad);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

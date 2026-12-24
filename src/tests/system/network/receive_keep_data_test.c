/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * A receive on a TCP or UDP socket that fails with EFAULT must not take
 * anything from the socket: the data is still there for the next call, in
 * order, and poll() and FIONREAD still report it. If a part was delivered
 * before the inaccessible buffer, the rest of a TCP stream is not lost
 * either.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <OS.h>


static int sChecks;
static int sFailures;
static const char* sFamily;
static char* sBad;


static void
check(int condition, const char* test, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s %s: %s (%ld, errno %s)\n", sFamily, test, what, value,
		strerror(errno));
}


static int
readable(int fd, int timeout)
{
	struct pollfd pollFD;
	pollFD.fd = fd;
	pollFD.events = POLLIN;
	pollFD.revents = 0;
	return poll(&pollFD, 1, timeout) == 1 && (pollFD.revents & POLLIN) != 0;
}


static int
available(int fd)
{
	int bytes = -1;
	if (ioctl(fd, FIONREAD, &bytes) != 0)
		return -1;
	return bytes;
}


/* recv() that does not wait forever if the data has been lost */
static ssize_t
receive(int fd, void* buffer, size_t length, int flags)
{
	if (!readable(fd, 2000)) {
		errno = ETIMEDOUT;
		return -1;
	}
	return recv(fd, buffer, length, flags);
}


/* reads until nothing more arrives; the number of bytes goes to _total */
static void
total_read(int fd, unsigned char* buffer, size_t size, ssize_t* _total)
{
	size_t total = 0;
	while (total < size) {
		ssize_t bytes = receive(fd, buffer + total, size - total, 0);
		if (bytes <= 0)
			break;
		total += bytes;
	}
	*_total = (ssize_t)total;
}


static void
fill(unsigned char* data, size_t length, unsigned start)
{
	size_t i;
	for (i = 0; i < length; i++)
		data[i] = (unsigned char)(start + i);
}


static int
matches(const unsigned char* data, size_t length, unsigned start)
{
	size_t i;
	for (i = 0; i < length; i++) {
		if (data[i] != (unsigned char)(start + i))
			return 0;
	}
	return 1;
}


/*
 * Two connected sockets on the loopback interface; fds[0] sends. Does not
 * wait forever where the loopback address of the family does not work.
 */
static int
connected_pair(int family, int type, int* fds)
{
	struct sockaddr_storage address;
	struct pollfd pollFD;
	socklen_t length;
	int error = 0;
	int flags;
	int fd = socket(family, type, 0);

	memset(&address, 0, sizeof(address));
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_family = AF_INET;
		in->sin_len = sizeof(*in);
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		length = sizeof(*in);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_family = AF_INET6;
		in6->sin6_len = sizeof(*in6);
		in6->sin6_addr = in6addr_loopback;
		length = sizeof(*in6);
	}
	if (fd < 0 || bind(fd, (struct sockaddr*)&address, length) != 0)
		return -1;
	length = sizeof(address);
	if (getsockname(fd, (struct sockaddr*)&address, &length) != 0
		|| (type == SOCK_STREAM && listen(fd, 1) != 0))
		return -1;
	fds[0] = socket(family, type, 0);
	if (fds[0] < 0)
		return -1;
	flags = fcntl(fds[0], F_GETFL);
	fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
	if (connect(fds[0], (struct sockaddr*)&address, length) != 0) {
		if (errno != EINPROGRESS)
			return -1;
		pollFD.fd = fds[0];
		pollFD.events = POLLOUT;
		length = sizeof(error);
		if (poll(&pollFD, 1, 3000) != 1
			|| getsockopt(fds[0], SOL_SOCKET, SO_ERROR, &error, &length) != 0
			|| error != 0) {
			return -1;
		}
	}
	fcntl(fds[0], F_SETFL, flags);
	if (type == SOCK_STREAM) {
		fds[1] = readable(fd, 3000) ? accept(fd, NULL, NULL) : -1;
		close(fd);
	} else
		fds[1] = fd;
	return fds[1] < 0 ? -1 : 0;
}


/* Reads until \a length bytes have arrived, \a chunk bytes at a time. */
static size_t
read_all(int fd, unsigned char* buffer, size_t length, size_t chunk)
{
	size_t total = 0;
	while (total < length) {
		size_t toRead = length - total < chunk ? length - total : chunk;
		ssize_t bytes = receive(fd, buffer + total, toRead, 0);
		if (bytes <= 0)
			break;
		total += bytes;
	}
	return total;
}


/*
 * A failed receive of the kind given, then everything has to arrive.
 * kind 0: recv() into an inaccessible buffer
 * kind 1: readv(), the first vector is inaccessible
 * kind 2: recvmsg(), an empty vector, then an inaccessible one
 * kind 3: recv() with MSG_PEEK
 * kind 4: recv() with MSG_WAITALL
 * kind 5: recv() on a non-blocking socket
 */
static void
tcp_nothing_delivered(int family, int kind)
{
	static const char* const kNames[] = { "TCP recv", "TCP readv",
		"TCP recvmsg", "TCP peek", "TCP waitall", "TCP nonblocking" };
	const char* name = kNames[kind];
	unsigned char data[100];
	unsigned char buffer[200];
	struct iovec vecs[2];
	struct msghdr message;
	ssize_t bytes;
	size_t total;
	int fds[2];

	if (connected_pair(family, SOCK_STREAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}
	if (kind == 5)
		fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);

	fill(data, sizeof(data), 1);
	bytes = send(fds[0], data, sizeof(data), 0);
	check(bytes == sizeof(data), name, "send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);

	errno = 0;
	switch (kind) {
		case 1:
			vecs[0].iov_base = sBad;
			vecs[0].iov_len = 60;
			vecs[1].iov_base = buffer;
			vecs[1].iov_len = 40;
			bytes = readv(fds[1], vecs, 2);
			break;
		case 2:
			vecs[0].iov_base = buffer;
			vecs[0].iov_len = 0;
			vecs[1].iov_base = sBad;
			vecs[1].iov_len = 100;
			memset(&message, 0, sizeof(message));
			message.msg_iov = vecs;
			message.msg_iovlen = 2;
			bytes = recvmsg(fds[1], &message, 0);
			break;
		case 3:
			bytes = recv(fds[1], sBad, 100, MSG_PEEK);
			break;
		case 4:
			bytes = recv(fds[1], sBad, 100, MSG_WAITALL);
			break;
		default:
			bytes = recv(fds[1], sBad, 100, 0);
			break;
	}
	check(bytes < 0 && errno == EFAULT, name, "fails with EFAULT",
		(long)bytes);

	check(readable(fds[1], 0), name, "still readable after the failure", 0);
	check(available(fds[1]) == (int)sizeof(data), name,
		"FIONREAD after the failure", available(fds[1]));

	/* more data arrives behind what was not delivered */
	fill(data, sizeof(data), 101);
	bytes = send(fds[0], data, sizeof(data), 0);
	check(bytes == sizeof(data), name, "second send()", (long)bytes);

	memset(buffer, 0, sizeof(buffer));
	total = read_all(fds[1], buffer, 200, kind == 0 ? 7 : 200);
	check(total == 200, name, "all bytes arrive", (long)total);
	check(matches(buffer, total, 1), name, "the bytes are in order", 0);

	if (kind == 5) {
		errno = 0;
		bytes = recv(fds[1], buffer, sizeof(buffer), 0);
		check(bytes < 0 && errno == EAGAIN, name, "then EAGAIN", (long)bytes);
	}

	/* and then the end of the stream */
	close(fds[0]);
	bytes = receive(fds[1], buffer, sizeof(buffer), 0);
	check(bytes == 0, name, "end of stream", (long)bytes);
	close(fds[1]);
}


/* A part is delivered before the inaccessible vector: the rest stays. */
static void
tcp_part_delivered(int family)
{
	const char* name = "TCP part";
	unsigned char data[100];
	unsigned char buffer[100];
	struct iovec vecs[2];
	ssize_t bytes;
	size_t total;
	int fds[2];

	if (connected_pair(family, SOCK_STREAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}

	fill(data, sizeof(data), 1);
	bytes = send(fds[0], data, sizeof(data), 0);
	check(bytes == sizeof(data), name, "send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);

	memset(buffer, 0, sizeof(buffer));
	vecs[0].iov_base = buffer;
	vecs[0].iov_len = 30;
	vecs[1].iov_base = sBad;
	vecs[1].iov_len = 40;
	errno = 0;
	bytes = readv(fds[1], vecs, 2);
	check(bytes == 30, name, "returns what was delivered", (long)bytes);
	check(matches(buffer, 30, 1), name, "the first part is right", 0);
	check(available(fds[1]) == 70, name, "FIONREAD after the failure",
		available(fds[1]));

	total = read_all(fds[1], buffer + 30, 70, 70);
	check(total == 70, name, "the rest arrives", (long)total);
	check(matches(buffer, 30 + total, 1), name, "the bytes are in order", 0);

	close(fds[0]);
	close(fds[1]);
}


/*
 * Two datagrams are queued. A failed receive of the kind given must leave
 * both.
 * kind 0: recv() into an inaccessible buffer
 * kind 1: recvmsg(), an empty vector, then an inaccessible one
 * kind 2: recv() with MSG_PEEK
 * kind 3: recv() on a non-blocking socket
 */
static void
udp_nothing_delivered(int family, int kind)
{
	static const char* const kNames[] = { "UDP recv", "UDP recvmsg",
		"UDP peek", "UDP nonblocking" };
	const char* name = kNames[kind];
	unsigned char data[60];
	unsigned char buffer[100];
	struct sockaddr_storage from;
	struct sockaddr_storage sender;
	socklen_t fromLength = sizeof(from);
	socklen_t senderLength = sizeof(sender);
	struct iovec vecs[2];
	struct msghdr message;
	ssize_t bytes;
	int before;
	int fds[2];

	if (connected_pair(family, SOCK_DGRAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}
	if (kind == 3)
		fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
	getsockname(fds[0], (struct sockaddr*)&sender, &senderLength);

	fill(data, 40, 1);
	bytes = send(fds[0], data, 40, 0);
	check(bytes == 40, name, "send()", (long)bytes);
	fill(data, 60, 101);
	bytes = send(fds[0], data, 60, 0);
	check(bytes == 60, name, "second send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);
	/* loopback delivery is immediate, but be patient with the second one */
	snooze(100000);
	before = available(fds[1]);

	errno = 0;
	switch (kind) {
		case 1:
			vecs[0].iov_base = buffer;
			vecs[0].iov_len = 0;
			vecs[1].iov_base = sBad;
			vecs[1].iov_len = 100;
			memset(&message, 0, sizeof(message));
			message.msg_iov = vecs;
			message.msg_iovlen = 2;
			bytes = recvmsg(fds[1], &message, 0);
			break;
		case 2:
			bytes = recv(fds[1], sBad, 100, MSG_PEEK);
			break;
		default:
			bytes = recv(fds[1], sBad, 100, 0);
			break;
	}
	check(bytes < 0 && errno == EFAULT, name, "fails with EFAULT",
		(long)bytes);

	check(readable(fds[1], 0), name, "still readable after the failure", 0);
	check(before > 0 && available(fds[1]) == before, name,
		"FIONREAD as before the failure", available(fds[1]));

	memset(buffer, 0, sizeof(buffer));
	memset(&from, 0, sizeof(from));
	if (readable(fds[1], 2000)) {
		bytes = recvfrom(fds[1], buffer, sizeof(buffer), 0,
			(struct sockaddr*)&from, &fromLength);
	} else
		bytes = -1;
	check(bytes == 40 && matches(buffer, 40, 1), name,
		"the first datagram is still there", (long)bytes);
	check(bytes >= 0 && fromLength == senderLength
		&& memcmp(&from, &sender, senderLength) == 0, name,
		"with its sender's address", (long)fromLength);

	memset(buffer, 0, sizeof(buffer));
	bytes = receive(fds[1], buffer, sizeof(buffer), 0);
	check(bytes == 60 && matches(buffer, 60, 101), name,
		"then the second datagram", (long)bytes);

	if (kind == 3) {
		errno = 0;
		bytes = recv(fds[1], buffer, sizeof(buffer), 0);
		check(bytes < 0 && errno == EAGAIN, name, "then EAGAIN", (long)bytes);
	} else
		check(!readable(fds[1], 0), name, "then nothing", 0);

	close(fds[0]);
	close(fds[1]);
}


/*
 * A part of a datagram is delivered before the inaccessible vector: that is
 * a truncated datagram, and the next one follows.
 */
static void
udp_part_delivered(int family)
{
	const char* name = "UDP part";
	unsigned char data[60];
	unsigned char buffer[100];
	struct iovec vecs[2];
	ssize_t bytes;
	int fds[2];

	if (connected_pair(family, SOCK_DGRAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}

	fill(data, 40, 1);
	bytes = send(fds[0], data, 40, 0);
	check(bytes == 40, name, "send()", (long)bytes);
	fill(data, 60, 101);
	bytes = send(fds[0], data, 60, 0);
	check(bytes == 60, name, "second send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);

	memset(buffer, 0, sizeof(buffer));
	vecs[0].iov_base = buffer;
	vecs[0].iov_len = 10;
	vecs[1].iov_base = sBad;
	vecs[1].iov_len = 30;
	bytes = readv(fds[1], vecs, 2);
	check(bytes == 10 && matches(buffer, 10, 1), name,
		"returns what was delivered", (long)bytes);

	memset(buffer, 0, sizeof(buffer));
	bytes = receive(fds[1], buffer, sizeof(buffer), 0);
	check(bytes == 60 && matches(buffer, 60, 101), name,
		"then the second datagram", (long)bytes);

	close(fds[0]);
	close(fds[1]);
}


/*
 * shutdown(SHUT_RD) after a failed receive: TCP still returns what it has
 * queued, so what the failed call has left must come before it. Whatever
 * arrives has to be the stream from its first byte on.
 */
static void
tcp_shutdown_read(int family)
{
	const char* name = "TCP shutdown(SHUT_RD)";
	unsigned char data[100];
	unsigned char buffer[200];
	ssize_t bytes;
	size_t total;
	int tries;
	int fds[2];

	if (connected_pair(family, SOCK_STREAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}

	fill(data, sizeof(data), 1);
	bytes = send(fds[0], data, sizeof(data), 0);
	check(bytes == sizeof(data), name, "send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);
	/* all of it has to be queued at the receiver before the failed call */
	for (tries = 0; tries < 300 && available(fds[1]) < (int)sizeof(data);
			tries++) {
		usleep(10000);
	}

	errno = 0;
	bytes = recv(fds[1], sBad, 50, 0);
	check(bytes == -1 && errno == EFAULT, name,
		"recv() of 50 bytes into a bad buffer fails with EFAULT", (long)bytes);

	check(shutdown(fds[1], SHUT_RD) == 0, name, "shutdown()", 0);

	/* whatever the socket reports after that, the test must not wait */
	fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);

	total = 0;
	memset(buffer, 0, sizeof(buffer));
	while (total < sizeof(buffer)) {
		bytes = receive(fds[1], buffer + total, sizeof(buffer) - total, 0);
		if (bytes <= 0)
			break;
		total += bytes;
	}
	check(matches(buffer, total, 1), name,
		"what is read starts with the first byte sent", (long)total);
	check(total == sizeof(data), name, "all bytes are read", (long)total);

	close(fds[0]);
	close(fds[1]);
}


/*
 * What a failed receive has left is in-band data: recv() with MSG_OOB must
 * not return it. TCP has no out-of-band data here and refuses the flag.
 */
static void
tcp_out_of_band(int family)
{
	const char* name = "TCP MSG_OOB";
	unsigned char data[100];
	unsigned char buffer[200];
	ssize_t bytes;
	ssize_t plain;
	int fds[2];

	if (connected_pair(family, SOCK_STREAM, fds) != 0) {
		check(0, name, "setup", -1);
		return;
	}
	fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);

	fill(data, sizeof(data), 1);
	bytes = send(fds[0], data, sizeof(data), 0);
	check(bytes == sizeof(data), name, "send()", (long)bytes);
	check(readable(fds[1], 5000), name, "readable after send()", 0);

	/* what the call returns with nothing left by a failed receive */
	errno = 0;
	plain = recv(fds[1], buffer, sizeof(buffer), MSG_OOB);
	check(plain == -1, name, "recv(MSG_OOB) returns no in-band data",
		(long)plain);

	errno = 0;
	bytes = recv(fds[1], sBad, sizeof(data), 0);
	check(bytes == -1 && errno == EFAULT, name,
		"recv() into a bad buffer fails with EFAULT", (long)bytes);

	errno = 0;
	memset(buffer, 0, sizeof(buffer));
	bytes = recv(fds[1], buffer, sizeof(buffer), MSG_OOB);
	check(bytes == plain, name,
		"recv(MSG_OOB) after the failed call returns the same", (long)bytes);

	total_read(fds[1], buffer, sizeof(buffer), &bytes);
	check(bytes == sizeof(data) && matches(buffer, sizeof(data), 1), name,
		"then all bytes are read in order", (long)bytes);

	close(fds[0]);
	close(fds[1]);
}


static void
test_family(const char* name, int family)
{
	int kind;
	int fds[2];

	sFamily = name;
	if (connected_pair(family, SOCK_STREAM, fds) != 0) {
		printf("%s: no connection over the loopback interface, skipped\n",
			name);
		return;
	}
	close(fds[0]);
	close(fds[1]);

	for (kind = 0; kind < 6; kind++)
		tcp_nothing_delivered(family, kind);
	tcp_part_delivered(family);
	tcp_shutdown_read(family);
	tcp_out_of_band(family);
	for (kind = 0; kind < 4; kind++)
		udp_nothing_delivered(family, kind);
	udp_part_delivered(family);
}


int
main(void)
{
	/* so that the output is there if a check never returns */
	setvbuf(stdout, NULL, _IONBF, 0);

	sBad = (char*)mmap(NULL, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
		-1, 0);
	if (sBad == (char*)MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	test_family("IPv4", AF_INET);
	test_family("IPv6", AF_INET6);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

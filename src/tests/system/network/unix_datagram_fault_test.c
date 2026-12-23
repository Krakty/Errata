/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * A UNIX datagram (or sequenced packet) is transferred as a whole or not at
 * all, also if one of the caller's buffers turns out not to be accessible
 * after a part has been copied: the call fails with EFAULT, a failed send
 * leaves nothing behind in the receiver's queue, and a failed receive leaves
 * the datagram there. The datagrams that follow arrive unchanged.
 *
 * Linux drops the datagram a failed receive was for, so the checks after
 * those fail there; the ones for sending pass.
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>


static const char* sType;
static int sChecks;
static int sFailures;
static char* sBad;
	/* an address nothing can be read from or written to */
static char sOne[100];
static char sTwo[70];
static char sBuffer[1000];


static void
check(int condition, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s: %s (%ld, errno %s)\n", sType, what, value,
		strerror(errno));
}


static int
readable(int fd)
{
	struct pollfd pollFD;
	pollFD.fd = fd;
	pollFD.events = POLLIN;
	pollFD.revents = 0;
	return poll(&pollFD, 1, 0) > 0 && (pollFD.revents & POLLIN) != 0;
}


/* Sends the list, with a copy of the descriptor "pass" unless that is -1. */
static ssize_t
send_vectors(int fd, struct iovec* vecs, int count, int pass)
{
	union {
		struct cmsghdr header;
		char space[64];
	} control;
	struct msghdr message;

	memset(&message, 0, sizeof(message));
	message.msg_iov = vecs;
	message.msg_iovlen = count;
	if (pass >= 0) {
		struct cmsghdr* header;
		memset(&control, 0, sizeof(control));
		message.msg_control = control.space;
		message.msg_controllen = CMSG_SPACE(sizeof(int));
		header = CMSG_FIRSTHDR(&message);
		header->cmsg_level = SOL_SOCKET;
		header->cmsg_type = SCM_RIGHTS;
		header->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(header), &pass, sizeof(int));
	}
	return sendmsg(fd, &message, 0);
}


/* Receives without waiting; returns the number of descriptors in *_passed. */
static ssize_t
receive_vectors(int fd, struct iovec* vecs, int count, int flags,
	int* _passed)
{
	union {
		struct cmsghdr header;
		char space[256];
	} control;
	struct msghdr message;
	struct cmsghdr* header;
	ssize_t bytes;

	*_passed = 0;
	memset(&message, 0, sizeof(message));
	message.msg_iov = vecs;
	message.msg_iovlen = count;
	message.msg_control = control.space;
	message.msg_controllen = sizeof(control.space);
	bytes = recvmsg(fd, &message, MSG_DONTWAIT | flags);
	if (bytes < 0)
		return bytes;

	for (header = CMSG_FIRSTHDR(&message); header != NULL;
			header = CMSG_NXTHDR(&message, header)) {
		int fds[8];
		int i;
		int n = (int)((header->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		if (header->cmsg_type != SCM_RIGHTS)
			continue;
		if (n > 8)
			n = 8;
		memcpy(fds, CMSG_DATA(header), n * sizeof(int));
		for (i = 0; i < n; i++)
			close(fds[i]);
		*_passed += n;
	}
	return bytes;
}


/* The next datagram must be this one, with that many descriptors. */
static void
expect(int fd, const char* data, size_t size, int descriptors,
	const char* what)
{
	struct iovec vec;
	int passed;
	ssize_t bytes;

	vec.iov_base = sBuffer;
	vec.iov_len = sizeof(sBuffer);
	memset(sBuffer, 0, sizeof(sBuffer));
	errno = 0;
	bytes = receive_vectors(fd, &vec, 1, 0, &passed);
	check(bytes == (ssize_t)size, what, (long)bytes);
	check(memcmp(sBuffer, data, size) == 0, "its contents", 0);
	check(passed == descriptors, "its descriptors", passed);
}


static void
expect_nothing(int fd, const char* what)
{
	ssize_t bytes;
	check(!readable(fd), "poll() reports nothing", 0);
	errno = 0;
	bytes = recv(fd, sBuffer, sizeof(sBuffer), MSG_DONTWAIT);
	check(bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK), what,
		(long)bytes);
}


static void
test_send(int from, int to, int badIndex, int pass)
{
	struct iovec vecs[3];
	ssize_t bytes;
	int i;

	for (i = 0; i < 3; i++) {
		vecs[i].iov_base = i == badIndex ? sBad : sOne + i * 20;
		vecs[i].iov_len = 20;
	}

	/* on an empty queue */
	errno = 0;
	bytes = send_vectors(from, vecs, 3, pass);
	check(bytes < 0 && errno == EFAULT, "sendmsg() fails with EFAULT",
		(long)bytes);
	errno = 0;
	bytes = writev(from, vecs, 3);
	check(bytes < 0 && errno == EFAULT, "writev() fails with EFAULT",
		(long)bytes);
	expect_nothing(to, "nothing arrives after failed sends");

	/* between two datagrams */
	bytes = send(from, sOne, sizeof(sOne), 0);
	check(bytes == sizeof(sOne), "send() of the first", (long)bytes);
	errno = 0;
	bytes = send_vectors(from, vecs, 3, pass);
	check(bytes < 0 && errno == EFAULT, "sendmsg() between two datagrams",
		(long)bytes);
	bytes = send(from, sTwo, sizeof(sTwo), 0);
	check(bytes == sizeof(sTwo), "send() of the second", (long)bytes);
	expect(to, sOne, sizeof(sOne), 0, "the first datagram");
	expect(to, sTwo, sizeof(sTwo), 0, "the second datagram");
	expect_nothing(to, "nothing is left");
}


static void
test_receive(int from, int to, int badIndex, int pass)
{
	struct iovec vecs[3];
	struct iovec source;
	ssize_t bytes;
	int passed;
	int i;

	for (i = 0; i < 3; i++) {
		vecs[i].iov_base = i == badIndex ? sBad : sBuffer + i * 20;
		vecs[i].iov_len = 20;
	}

	source.iov_base = sOne;
	source.iov_len = sizeof(sOne);
	bytes = send_vectors(from, &source, 1, pass);
	check(bytes == sizeof(sOne), "sendmsg() of the first", (long)bytes);
	bytes = send(from, sTwo, sizeof(sTwo), 0);
	check(bytes == sizeof(sTwo), "send() of the second", (long)bytes);

	errno = 0;
	bytes = receive_vectors(to, vecs, 3, 0, &passed);
	check(bytes < 0 && errno == EFAULT, "recvmsg() fails with EFAULT",
		(long)bytes);
	errno = 0;
	bytes = receive_vectors(to, vecs, 3, MSG_PEEK, &passed);
	check(bytes < 0 && errno == EFAULT, "MSG_PEEK fails with EFAULT",
		(long)bytes);
	errno = 0;
	bytes = readv(to, vecs, 3);
	check(bytes < 0 && errno == EFAULT, "readv() fails with EFAULT",
		(long)bytes);

	expect(to, sOne, sizeof(sOne), pass >= 0 ? 1 : 0, "the first datagram");
	expect(to, sTwo, sizeof(sTwo), 0, "the second datagram");
	expect_nothing(to, "nothing is left");
}


/* What must go on working: truncation, peeking, descriptors, wrap-around. */
static void
test_regular(int from, int to, int pass)
{
	struct iovec vecs[3];
	ssize_t bytes;
	int passed;
	int i;

	for (i = 0; i < 3000; i++) {
		vecs[0].iov_base = sOne;
		vecs[0].iov_len = 60;
		vecs[1].iov_base = NULL;
		vecs[1].iov_len = 0;
		vecs[2].iov_base = sOne + 60;
		vecs[2].iov_len = 40;
		bytes = send_vectors(from, vecs, 3, i % 3 == 0 ? pass : -1);
		check(bytes == 100, "sendmsg() in the loop", (long)bytes);
		bytes = send_vectors(from, vecs + 1, 1, -1);
		check(bytes == 0, "sendmsg() of an empty datagram", (long)bytes);
		vecs[0].iov_base = sTwo;
		vecs[0].iov_len = sizeof(sTwo);
		bytes = send_vectors(from, vecs, 1, i % 2 == 0 ? pass : -1);
		check(bytes == sizeof(sTwo), "sendmsg() of the second", (long)bytes);

		memset(sBuffer, 0, sizeof(sBuffer));
		vecs[0].iov_base = sBuffer;
		vecs[0].iov_len = 30;
		if (i % 5 == 0) {
			bytes = receive_vectors(to, vecs, 1, MSG_PEEK, &passed);
			check(bytes == 30 && memcmp(sBuffer, sOne, 30) == 0,
				"a peek", (long)bytes);
		}
		if (i % 7 == 0) {
			/* cut off: the rest is gone, not part of the next one */
			bytes = receive_vectors(to, vecs, 1, 0, &passed);
			check(bytes == 30 && memcmp(sBuffer, sOne, 30) == 0,
				"a short buffer", (long)bytes);
			check(passed == (i % 3 == 0 ? 1 : 0), "descriptors", passed);
		} else
			expect(to, sOne, 100, i % 3 == 0 ? 1 : 0, "in the loop");
		expect(to, sOne, 0, 0, "the empty datagram");
		expect(to, sTwo, sizeof(sTwo), i % 2 == 0 ? 1 : 0, "the second");
	}
	expect_nothing(to, "nothing is left");
}


static void
test_type(const char* name, int type, int pass)
{
	int fds[2];
	int bad;

	sType = name;
	if (socketpair(AF_UNIX, type, 0, fds) != 0) {
		check(0, "socketpair()", -1);
		return;
	}
	for (bad = 0; bad < 3; bad++) {
		test_send(fds[0], fds[1], bad, -1);
		test_send(fds[0], fds[1], bad, pass);
		test_receive(fds[0], fds[1], bad, -1);
		test_receive(fds[0], fds[1], bad, pass);
	}
	test_regular(fds[0], fds[1], pass);
	close(fds[0]);
	close(fds[1]);
}


int
main(void)
{
	int pipeFDs[2];
	int i;

	for (i = 0; i < (int)sizeof(sOne); i++)
		sOne[i] = (char)('A' + i % 26);
	for (i = 0; i < (int)sizeof(sTwo); i++)
		sTwo[i] = (char)('0' + i % 10);
	sBad = (char*)mmap(NULL, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
		-1, 0);
	if (sBad == (char*)MAP_FAILED || pipe(pipeFDs) != 0) {
		fprintf(stderr, "cannot set up: %s\n", strerror(errno));
		return 2;
	}

	test_type("SOCK_DGRAM", SOCK_DGRAM, pipeFDs[0]);
	test_type("SOCK_SEQPACKET", SOCK_SEQPACKET, pipeFDs[0]);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

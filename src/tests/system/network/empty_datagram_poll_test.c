/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * A datagram socket is readable as soon as a datagram is queued: poll() and
 * select() must report an empty datagram, and any datagram whatever the
 * receive low water mark, also when it was queued before they were called.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


// Polls without waiting, so that only an already queued datagram counts,
// until the asynchronous loopback delivery has queued it.
static int
queued_readable(int fd)
{
	for (int i = 0; i < 200; i++) {
		struct pollfd pollFD = { fd, POLLIN, 0 };
		if (poll(&pollFD, 1, 0) == 1 && (pollFD.revents & POLLIN) != 0)
			return 1;
		usleep(10000);
	}
	return 0;
}


static int
select_readable(int fd)
{
	fd_set set;
	FD_ZERO(&set);
	FD_SET(fd, &set);
	struct timeval timeout = { 0, 0 };
	return select(fd + 1, &set, NULL, NULL, &timeout) == 1
		&& FD_ISSET(fd, &set);
}


static int
poll_now(int fd)
{
	struct pollfd pollFD = { fd, POLLIN, 0 };
	return poll(&pollFD, 1, 0);
}


// Binds a receiver to the loopback address and connects a sender to it.
static void
udp_pair(int family, int* _receiver, int* _sender)
{
	struct sockaddr_storage address;
	memset(&address, 0, sizeof(address));
	socklen_t length;
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)&address;
		in->sin_family = AF_INET;
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		length = sizeof(*in);
	} else {
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)&address;
		in6->sin6_family = AF_INET6;
		in6->sin6_addr = in6addr_loopback;
		length = sizeof(*in6);
	}

	*_receiver = socket(family, SOCK_DGRAM, 0);
	bind(*_receiver, (struct sockaddr*)&address, length);
	getsockname(*_receiver, (struct sockaddr*)&address, &length);
	*_sender = socket(family, SOCK_DGRAM, 0);
	connect(*_sender, (struct sockaddr*)&address, length);
}


static void
test_queued_empty_datagram(int family, const char* name)
{
	int receiver, sender;
	udp_pair(family, &receiver, &sender);
	char what[128];

	snprintf(what, sizeof(what), "%s: sending an empty datagram", name);
	check(send(sender, "", 0, 0) == 0, what);

	snprintf(what, sizeof(what),
		"%s: poll() reports a queued empty datagram", name);
	check(queued_readable(receiver), what);
	snprintf(what, sizeof(what),
		"%s: select() reports a queued empty datagram", name);
	check(select_readable(receiver), what);

	char buffer[16];
	snprintf(what, sizeof(what), "%s: the empty datagram is read", name);
	check(recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) == 0, what);
	snprintf(what, sizeof(what), "%s: not readable once it is read", name);
	check(poll_now(receiver) == 0 && !select_readable(receiver), what);

	close(sender);
	close(receiver);
}


static void
test_low_water_mark(void)
{
	int receiver, sender;
	udp_pair(AF_INET, &receiver, &sender);

	int lowWaterMark = 64;
	setsockopt(receiver, SOL_SOCKET, SO_RCVLOWAT, &lowWaterMark,
		sizeof(lowWaterMark));
	send(sender, "datagram", 8, 0);

	check(queued_readable(receiver),
		"a datagram smaller than the low water mark is readable");
	char buffer[16];
	check(recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) == 8,
		"that datagram is read");

	close(sender);
	close(receiver);
}


static void*
send_later(void* _sender)
{
	usleep(100000);
	send(*(int*)_sender, "", 0, 0);
	return NULL;
}


static void
test_waiting_poll(void)
{
	int receiver, sender;
	udp_pair(AF_INET, &receiver, &sender);

	pthread_t thread;
	pthread_create(&thread, NULL, send_later, &sender);
	struct pollfd pollFD = { receiver, POLLIN, 0 };
	int result = poll(&pollFD, 1, 2000);
	pthread_join(thread, NULL);
	check(result == 1 && (pollFD.revents & POLLIN) != 0,
		"a waiting poll() wakes up for an empty datagram");

	close(sender);
	close(receiver);
}


static void
test_unix_datagram(void)
{
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets) != 0) {
		check(0, "AF_UNIX datagram socketpair()");
		return;
	}

	check(send(sockets[0], "", 0, 0) == 0,
		"AF_UNIX: sending an empty datagram");
	check(queued_readable(sockets[1]),
		"AF_UNIX: poll() reports a queued empty datagram");
	char buffer[16];
	check(recv(sockets[1], buffer, sizeof(buffer), MSG_DONTWAIT) == 0,
		"AF_UNIX: the empty datagram is read");
	check(poll_now(sockets[1]) == 0, "AF_UNIX: not readable once it is read");

	close(sockets[0]);
	close(sockets[1]);
}


int
main()
{
	test_queued_empty_datagram(AF_INET, "IPv4");
	test_queued_empty_datagram(AF_INET6, "IPv6");
	test_low_water_mark();
	test_waiting_poll();
	test_unix_datagram();

	if (sFailures == 0)
		printf("all checks passed\n");
	else
		printf("%d checks FAILED\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

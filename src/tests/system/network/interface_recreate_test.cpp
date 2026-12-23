/*
 * Copyright 2026, Errata contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Helper of interface_recreate_qemu_test.sh, which removes a network
 * interface and adds it again while sockets still refer to it:
 *
 *	interface_recreate_test hold <interface> <host> <port>
 *		Connects a TCP socket to <host>:<port>, joins an IPv4 and an IPv6
 *		multicast group on <interface>, prints "holding", and keeps all of
 *		it until it is killed. The route of the connection and the groups
 *		reference the interface, also after it was removed.
 *		On SIGUSR1 it joins the same groups with the same sockets on the
 *		interface that has that name now, and prints "rejoined <index>" or
 *		why it could not: the memberships of an interface that was removed
 *		must not stand in the way of joining on the one added after it.
 *
 *	interface_recreate_test echo <host> <port> <bytes>
 *		Sends <bytes> bytes to an echo server at <host>:<port> over a new
 *		TCP connection, and checks that they come back unchanged.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


static int
connect_to(const char* host, const char* port)
{
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(atoi(port));
	if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
		fprintf(stderr, "invalid address %s\n", host);
		return -1;
	}

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	struct timeval timeout = { 20, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

	if (connect(fd, (struct sockaddr*)&address, sizeof(address)) != 0) {
		fprintf(stderr, "connect to %s:%s: %s\n", host, port,
			strerror(errno));
		close(fd);
		return -1;
	}

	return fd;
}


static int
join_groups(int udp, int udp6, unsigned index)
{
	struct group_req request;
	memset(&request, 0, sizeof(request));
	request.gr_interface = index;
	struct sockaddr_in* group = (struct sockaddr_in*)&request.gr_group;
	group->sin_family = AF_INET;
	group->sin_len = sizeof(struct sockaddr_in);
	inet_pton(AF_INET, "239.255.77.77", &group->sin_addr);
	if (setsockopt(udp, IPPROTO_IP, MCAST_JOIN_GROUP, &request,
			sizeof(request)) != 0) {
		printf("joining the IPv4 group on %u: %s\n", index, strerror(errno));
		return -1;
	}

	struct ipv6_mreq request6;
	memset(&request6, 0, sizeof(request6));
	inet_pton(AF_INET6, "ff02::7777", &request6.ipv6mr_multiaddr);
	request6.ipv6mr_interface = index;
	if (setsockopt(udp6, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request6,
			sizeof(request6)) != 0) {
		printf("joining the IPv6 group on %u: %s\n", index, strerror(errno));
		return -1;
	}

	return 0;
}


static int
hold(const char* interface, const char* host, const char* port)
{
	unsigned index = if_nametoindex(interface);
	if (index == 0) {
		fprintf(stderr, "no interface %s\n", interface);
		return 1;
	}

	// (blocked before anything else, for sigwait() below)
	sigset_t signals;
	sigemptyset(&signals);
	sigaddset(&signals, SIGUSR1);
	sigprocmask(SIG_BLOCK, &signals, NULL);

	int tcp = connect_to(host, port);
	if (tcp < 0)
		return 1;
	if (write(tcp, "x", 1) != 1) {
		perror("write");
		return 1;
	}

	int udp = socket(AF_INET, SOCK_DGRAM, 0);
	int udp6 = socket(AF_INET6, SOCK_DGRAM, 0);
	if (udp < 0 || udp6 < 0) {
		perror("socket");
		return 1;
	}
	if (join_groups(udp, udp6, index) != 0)
		return 1;

	printf("holding\n");
	fflush(stdout);

	for (;;) {
		int signal;
		if (sigwait(&signals, &signal) != 0)
			continue;

		index = if_nametoindex(interface);
		if (index == 0)
			printf("no interface %s\n", interface);
		else if (join_groups(udp, udp6, index) == 0)
			printf("rejoined %u\n", index);
		fflush(stdout);
	}

	return 0;
}


static int
echo(const char* host, const char* port, size_t total)
{
	int fd = connect_to(host, port);
	if (fd < 0)
		return 1;

	uint8_t out[1024];
	uint8_t in[1024];
	size_t done = 0;
	while (done < total) {
		size_t length = total - done < sizeof(out) ? total - done : sizeof(out);
		for (size_t i = 0; i < length; i++)
			out[i] = (uint8_t)((done + i) * 31 + 7);

		if (write(fd, out, length) != (ssize_t)length) {
			fprintf(stderr, "write at %lu: %s\n", (unsigned long)done,
				strerror(errno));
			return 1;
		}

		size_t received = 0;
		while (received < length) {
			ssize_t bytes = read(fd, in + received, length - received);
			if (bytes <= 0) {
				fprintf(stderr, "read at %lu: %s\n",
					(unsigned long)(done + received),
					bytes == 0 ? "connection closed" : strerror(errno));
				return 1;
			}
			received += bytes;
		}

		if (memcmp(in, out, length) != 0) {
			fprintf(stderr, "data differs at %lu\n", (unsigned long)done);
			return 1;
		}
		done += length;
	}

	close(fd);
	printf("echoed %lu bytes\n", (unsigned long)total);
	return 0;
}


int
main(int argc, char** argv)
{
	signal(SIGPIPE, SIG_IGN);

	if (argc == 5 && strcmp(argv[1], "hold") == 0)
		return hold(argv[2], argv[3], argv[4]);
	if (argc == 5 && strcmp(argv[1], "echo") == 0)
		return echo(argv[2], argv[3], strtoul(argv[4], NULL, 0));

	fprintf(stderr, "usage: %s hold <interface> <host> <port>\n"
		"       %s echo <host> <port> <bytes>\n", argv[0], argv[0]);
	return 2;
}

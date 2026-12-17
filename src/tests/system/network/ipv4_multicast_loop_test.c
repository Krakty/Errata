/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A socket that joined a multicast group on the default interface receives
 * the datagrams this host sends to that group (IP_MULTICAST_LOOP is on by
 * default), and does not when IP_MULTICAST_LOOP is off.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const char* kGroup = "239.255.0.42";


static int
receives(int receiver, int sender, const struct sockaddr_in* group)
{
	if (sendto(sender, "PING", 4, 0, (const struct sockaddr*)group,
			sizeof(*group)) != 4) {
		printf("note: sendto(): %s\n", strerror(errno));
		return -1;
	}
	struct pollfd pollFD = { receiver, POLLIN, 0 };
	if (poll(&pollFD, 1, 1000) != 1)
		return 0;
	char buffer[16];
	return recv(receiver, buffer, sizeof(buffer), 0) == 4;
}


int
main()
{
	int failures = 0;

	int receiver = socket(AF_INET, SOCK_DGRAM, 0);
	int on = 1;
	setsockopt(receiver, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	socklen_t length = sizeof(address);
	bind(receiver, (struct sockaddr*)&address, sizeof(address));
	getsockname(receiver, (struct sockaddr*)&address, &length);

	struct ip_mreq request;
	request.imr_multiaddr.s_addr = inet_addr(kGroup);
	request.imr_interface.s_addr = htonl(INADDR_ANY);
	if (setsockopt(receiver, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request,
			sizeof(request)) != 0) {
		printf("FAIL: IP_ADD_MEMBERSHIP: %s\n", strerror(errno));
		return 1;
	}

	struct sockaddr_in group = address;
	group.sin_addr.s_addr = inet_addr(kGroup);

	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	int result = receives(receiver, sender, &group);
	if (result < 0) {
		printf("SKIP: no route for multicast\n");
		return 0;
	}
	printf("%s: the own datagram to the group arrives\n",
		result ? "PASS" : "FAIL");
	if (!result)
		failures++;

	unsigned char off = 0;
	setsockopt(sender, IPPROTO_IP, IP_MULTICAST_LOOP, &off, sizeof(off));
	result = receives(receiver, sender, &group);
	printf("%s: with IP_MULTICAST_LOOP off it does not\n",
		result == 0 ? "PASS" : "FAIL");
	if (result != 0)
		failures++;

	close(sender);
	close(receiver);
	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

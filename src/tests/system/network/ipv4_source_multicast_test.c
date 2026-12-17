/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Source-specific IPv4 multicast: a socket can add more than one source to
 * a group with IP_ADD_SOURCE_MEMBERSHIP (RFC 3678 4.1.3), only datagrams
 * from the included sources arrive, and IP_ADD_SOURCE_MEMBERSHIP on a group
 * joined for all sources fails with EINVAL.
 *
 * The datagrams are this host's own, looped back on the first non-loopback
 * interface (IP_MULTICAST_LOOP), sent from that interface's address.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const char* kGroup = "232.1.2.3";
static const char* kOtherSource = "192.0.2.1";

static int sFailures = 0;


static void
check(int condition, const char* what)
{
	int error = errno;
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition) {
		printf("  (errno: %s)\n", strerror(error));
		sFailures++;
	}
	errno = 0;
}


static int
find_address(struct in_addr* address)
{
	struct ifaddrs* addresses;
	if (getifaddrs(&addresses) != 0)
		return 0;

	int found = 0;
	for (struct ifaddrs* entry = addresses; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET
			|| (entry->ifa_flags & IFF_LOOPBACK) != 0
			|| (entry->ifa_flags & IFF_UP) == 0)
			continue;
		*address = ((const struct sockaddr_in*)entry->ifa_addr)->sin_addr;
		found = 1;
		break;
	}
	freeifaddrs(addresses);
	return found;
}


static int
source_request(int fd, int option, struct in_addr interface,
	struct in_addr source)
{
	struct ip_mreq_source request;
	memset(&request, 0, sizeof(request));
	request.imr_multiaddr.s_addr = inet_addr(kGroup);
	request.imr_sourceaddr = source;
	request.imr_interface = interface;
	return setsockopt(fd, IPPROTO_IP, option, &request, sizeof(request));
}


// Returns 1 if the datagram arrived, 0 if not, -1 if it could not be sent.
static int
receives(int receiver, int sender, const struct sockaddr_in* group)
{
	if (sendto(sender, "PING", 4, 0, (const struct sockaddr*)group,
			sizeof(*group)) != 4) {
		printf("note: sendto(): %s\n", strerror(errno));
		return -1;
	}
	struct pollfd pollFD = { receiver, POLLIN, 0 };
	if (poll(&pollFD, 1, 500) != 1)
		return 0;
	char buffer[16];
	return recv(receiver, buffer, sizeof(buffer), 0) == 4;
}


int
main()
{
	struct in_addr own;
	if (!find_address(&own)) {
		printf("SKIP: no IPv4 interface besides loop\n");
		return 0;
	}
	struct in_addr other;
	other.s_addr = inet_addr(kOtherSource);

	int receiver = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_len = sizeof(address);
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	socklen_t length = sizeof(address);
	if (bind(receiver, (struct sockaddr*)&address, sizeof(address)) != 0
		|| getsockname(receiver, (struct sockaddr*)&address, &length) != 0) {
		printf("FAIL: bind(): %s\n", strerror(errno));
		return 1;
	}
	struct sockaddr_in group = address;
	group.sin_addr.s_addr = inet_addr(kGroup);

	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	if (setsockopt(sender, IPPROTO_IP, IP_MULTICAST_IF, &own, sizeof(own))
			!= 0) {
		printf("FAIL: IP_MULTICAST_IF: %s\n", strerror(errno));
		return 1;
	}

	check(source_request(receiver, IP_ADD_SOURCE_MEMBERSHIP, own, other) == 0,
		"IP_ADD_SOURCE_MEMBERSHIP with another source");
	int result = receives(receiver, sender, &group);
	if (result < 0) {
		printf("SKIP: no route for %s\n", kGroup);
		return 0;
	}
	check(result == 0, "a datagram from a source not included is filtered");

	check(source_request(receiver, IP_ADD_SOURCE_MEMBERSHIP, own, own) == 0,
		"IP_ADD_SOURCE_MEMBERSHIP with the own address as second source");
	check(receives(receiver, sender, &group) == 1,
		"a datagram from an included source arrives");

	check(source_request(receiver, IP_DROP_SOURCE_MEMBERSHIP, own, own) == 0,
		"IP_DROP_SOURCE_MEMBERSHIP with the own address");
	check(receives(receiver, sender, &group) == 0,
		"after that it is filtered again");
	check(source_request(receiver, IP_DROP_SOURCE_MEMBERSHIP, own, other)
			== 0,
		"IP_DROP_SOURCE_MEMBERSHIP with the last source leaves the group");

	struct ip_mreq request;
	request.imr_multiaddr.s_addr = inet_addr(kGroup);
	request.imr_interface = own;
	check(setsockopt(receiver, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request,
			sizeof(request)) == 0,
		"IP_ADD_MEMBERSHIP for all sources");
	check(source_request(receiver, IP_ADD_SOURCE_MEMBERSHIP, own, other) != 0
			&& errno == EINVAL,
		"IP_ADD_SOURCE_MEMBERSHIP on a group joined for all sources fails "
		"with EINVAL");
	check(setsockopt(receiver, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request,
			sizeof(request)) != 0 && errno == EADDRINUSE,
		"IP_ADD_MEMBERSHIP twice fails with EADDRINUSE");
	check(setsockopt(receiver, IPPROTO_IP, IP_DROP_MEMBERSHIP, &request,
			sizeof(request)) == 0,
		"IP_DROP_MEMBERSHIP");

	close(sender);
	close(receiver);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

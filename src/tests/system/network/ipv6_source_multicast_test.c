/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Source-specific IPv6 multicast (RFC 3678 protocol-independent options):
 * MCAST_JOIN_SOURCE_GROUP / MCAST_LEAVE_SOURCE_GROUP only let datagrams from
 * the included sources through, MCAST_BLOCK_SOURCE / MCAST_UNBLOCK_SOURCE
 * keep datagrams from a source out of a group joined for all sources.
 *
 * The datagrams are this host's own, looped back on the first non-loopback
 * interface (IPV6_MULTICAST_LOOP), sent from that interface's link-local
 * address. The stack gives every interface that can do IPv6 a route for
 * ff00::/8, so no route has to be added for the group; sendto() failing for
 * the lack of one is a failure.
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


static const char* kGroup = "ff05::4243";
static const char* kOtherSource = "2001:db8::1";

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
find_link_local(struct sockaddr_in6* address)
{
	struct ifaddrs* addresses;
	if (getifaddrs(&addresses) != 0)
		return 0;

	int found = 0;
	for (struct ifaddrs* entry = addresses; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET6
			|| (entry->ifa_flags & IFF_LOOPBACK) != 0
			|| (entry->ifa_flags & IFF_UP) == 0)
			continue;
		const struct sockaddr_in6* candidate
			= (const struct sockaddr_in6*)entry->ifa_addr;
		if (!IN6_IS_ADDR_LINKLOCAL(&candidate->sin6_addr))
			continue;
		memcpy(address, candidate, sizeof(*address));
		if (address->sin6_scope_id == 0)
			address->sin6_scope_id = if_nametoindex(entry->ifa_name);
		found = address->sin6_scope_id != 0;
		if (found)
			break;
	}
	freeifaddrs(addresses);
	return found;
}


static int
source_request(int fd, int option, unsigned index, const char* source,
	const struct sockaddr_in6* sourceAddress)
{
	struct group_source_req request;
	memset(&request, 0, sizeof(request));
	request.gsr_interface = index;

	struct sockaddr_in6* group = (struct sockaddr_in6*)&request.gsr_group;
	group->sin6_family = AF_INET6;
	group->sin6_len = sizeof(*group);
	inet_pton(AF_INET6, kGroup, &group->sin6_addr);

	struct sockaddr_in6* sourceAddr = (struct sockaddr_in6*)&request.gsr_source;
	if (sourceAddress != NULL)
		memcpy(sourceAddr, sourceAddress, sizeof(*sourceAddr));
	else {
		sourceAddr->sin6_family = AF_INET6;
		sourceAddr->sin6_len = sizeof(*sourceAddr);
		inet_pton(AF_INET6, source, &sourceAddr->sin6_addr);
	}

	return setsockopt(fd, IPPROTO_IPV6, option, &request, sizeof(request));
}


static int
group_request(int fd, int option, unsigned index)
{
	struct group_req request;
	memset(&request, 0, sizeof(request));
	request.gr_interface = index;
	struct sockaddr_in6* group = (struct sockaddr_in6*)&request.gr_group;
	group->sin6_family = AF_INET6;
	group->sin6_len = sizeof(*group);
	inet_pton(AF_INET6, kGroup, &group->sin6_addr);
	return setsockopt(fd, IPPROTO_IPV6, option, &request, sizeof(request));
}


// Returns 1 if the datagram arrived, 0 if not, -1 if it could not be sent.
static int
receives(int receiver, int sender, const struct sockaddr_in6* group)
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
	struct sockaddr_in6 own;
	if (!find_link_local(&own)) {
		printf("SKIP: no link-local IPv6 address besides loop\n");
		return 0;
	}
	unsigned index = own.sin6_scope_id;

	int receiver = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 address;
	memset(&address, 0, sizeof(address));
	address.sin6_family = AF_INET6;
	address.sin6_len = sizeof(address);
	address.sin6_addr = in6addr_any;
	socklen_t length = sizeof(address);
	if (bind(receiver, (struct sockaddr*)&address, sizeof(address)) != 0
		|| getsockname(receiver, (struct sockaddr*)&address, &length) != 0) {
		printf("FAIL: bind(): %s\n", strerror(errno));
		return 1;
	}
	struct sockaddr_in6 group = address;
	inet_pton(AF_INET6, kGroup, &group.sin6_addr);

	int sender = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 senderAddress = own;
	senderAddress.sin6_port = 0;
	if (bind(sender, (struct sockaddr*)&senderAddress, sizeof(senderAddress))
			!= 0
		|| setsockopt(sender, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index,
			sizeof(index)) != 0) {
		printf("FAIL: setting up the sender: %s\n", strerror(errno));
		return 1;
	}

	// include mode
	int status = source_request(receiver, MCAST_JOIN_SOURCE_GROUP, index,
		kOtherSource, NULL);
	check(status == 0, "MCAST_JOIN_SOURCE_GROUP with another source");

	int result = receives(receiver, sender, &group);
	if (result < 0) {
		printf("FAIL: no route for %s\n", kGroup);
		return 1;
	}
	check(result == 0, "a datagram from a source not included is filtered");

	status = source_request(receiver, MCAST_JOIN_SOURCE_GROUP, index, NULL,
		&own);
	check(status == 0, "MCAST_JOIN_SOURCE_GROUP with the own address");
	check(receives(receiver, sender, &group) == 1,
		"a datagram from an included source arrives");

	check(source_request(receiver, MCAST_LEAVE_SOURCE_GROUP, index, NULL,
			&own) == 0,
		"MCAST_LEAVE_SOURCE_GROUP with the own address");
	check(receives(receiver, sender, &group) == 0,
		"after that it is filtered again");

	check(source_request(receiver, MCAST_LEAVE_SOURCE_GROUP, index,
			kOtherSource, NULL) == 0,
		"MCAST_LEAVE_SOURCE_GROUP with the last source leaves the group");
	check(source_request(receiver, MCAST_LEAVE_SOURCE_GROUP, index,
			kOtherSource, NULL) != 0 && errno == EADDRNOTAVAIL,
		"leaving it again fails with EADDRNOTAVAIL");

	// exclude mode
	check(group_request(receiver, MCAST_JOIN_GROUP, index) == 0,
		"MCAST_JOIN_GROUP for all sources");
	check(receives(receiver, sender, &group) == 1,
		"a datagram from any source arrives");
	check(source_request(receiver, MCAST_BLOCK_SOURCE, index, NULL, &own)
			== 0,
		"MCAST_BLOCK_SOURCE with the own address");
	check(receives(receiver, sender, &group) == 0,
		"a datagram from a blocked source is filtered");
	check(source_request(receiver, MCAST_JOIN_SOURCE_GROUP, index,
			kOtherSource, NULL) != 0 && errno == EINVAL,
		"MCAST_JOIN_SOURCE_GROUP on a group joined for all sources fails "
		"with EINVAL");
	check(source_request(receiver, MCAST_UNBLOCK_SOURCE, index, NULL, &own)
			== 0,
		"MCAST_UNBLOCK_SOURCE with the own address");
	check(receives(receiver, sender, &group) == 1,
		"after that it arrives again");
	check(group_request(receiver, MCAST_LEAVE_GROUP, index) == 0,
		"MCAST_LEAVE_GROUP");

	close(sender);
	close(receiver);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

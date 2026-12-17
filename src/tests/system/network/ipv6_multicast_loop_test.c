/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * A socket that joined an IPv6 multicast group on the first non-loopback
 * interface receives the datagrams this host sends to that group on that
 * interface (IPV6_MULTICAST_LOOP is on by default), and does not when
 * IPV6_MULTICAST_LOOP is off. The datagram arrives as received on the
 * sending interface.
 *
 * The stack gives every interface that can do IPv6 a route for ff00::/8,
 * so no route has to be added for the group; sendto() failing for the lack
 * of one is a failure.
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


static const char* kGroup = "ff05::4242";


static unsigned
find_interface()
{
	struct ifaddrs* addresses;
	if (getifaddrs(&addresses) != 0)
		return 0;

	unsigned index = 0;
	for (struct ifaddrs* entry = addresses; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET6
			|| (entry->ifa_flags & IFF_LOOPBACK) != 0
			|| (entry->ifa_flags & IFF_UP) == 0)
			continue;
		index = if_nametoindex(entry->ifa_name);
		if (index != 0)
			break;
	}
	freeifaddrs(addresses);
	return index;
}


// Returns 1 if the datagram arrived, 0 if not, -1 if it could not be sent.
static int
receives(int receiver, int sender, const struct sockaddr_in6* group,
	unsigned* arrivedOn)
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
	char control[256];
	struct iovec vector = { buffer, sizeof(buffer) };
	struct msghdr message;
	memset(&message, 0, sizeof(message));
	message.msg_iov = &vector;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	if (recvmsg(receiver, &message, 0) != 4)
		return 0;

	*arrivedOn = 0;
	for (struct cmsghdr* header = CMSG_FIRSTHDR(&message); header != NULL;
			header = CMSG_NXTHDR(&message, header)) {
		if (header->cmsg_level == IPPROTO_IPV6
			&& header->cmsg_type == IPV6_PKTINFO) {
			struct in6_pktinfo info;
			memcpy(&info, CMSG_DATA(header), sizeof(info));
			*arrivedOn = info.ipi6_ifindex;
		}
	}
	return 1;
}


int
main()
{
	int failures = 0;

	unsigned index = find_interface();
	if (index == 0) {
		printf("SKIP: no IPv6 interface besides loop\n");
		return 0;
	}

	int receiver = socket(AF_INET6, SOCK_DGRAM, 0);
	int on = 1;
	setsockopt(receiver, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(receiver, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof(on));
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

	struct ipv6_mreq request;
	inet_pton(AF_INET6, kGroup, &request.ipv6mr_multiaddr);
	request.ipv6mr_interface = index;
	if (setsockopt(receiver, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request,
			sizeof(request)) != 0) {
		printf("FAIL: IPV6_JOIN_GROUP on interface %u: %s\n", index,
			strerror(errno));
		return 1;
	}

	struct sockaddr_in6 group = address;
	inet_pton(AF_INET6, kGroup, &group.sin6_addr);

	int sender = socket(AF_INET6, SOCK_DGRAM, 0);
	if (setsockopt(sender, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index,
			sizeof(index)) != 0) {
		printf("FAIL: IPV6_MULTICAST_IF %u: %s\n", index, strerror(errno));
		return 1;
	}

	unsigned arrivedOn = 0;
	int result = receives(receiver, sender, &group, &arrivedOn);
	if (result < 0) {
		printf("FAIL: no route for %s\n", kGroup);
		return 1;
	}
	printf("%s: the own datagram to %s on interface %u arrives\n",
		result ? "PASS" : "FAIL", kGroup, index);
	if (!result)
		failures++;
	else {
		printf("%s: it arrives as received on interface %u (got %u)\n",
			arrivedOn == index ? "PASS" : "FAIL", index, arrivedOn);
		if (arrivedOn != index)
			failures++;
	}

	int off = 0;
	setsockopt(sender, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &off, sizeof(off));
	result = receives(receiver, sender, &group, &arrivedOn);
	printf("%s: with IPV6_MULTICAST_LOOP off it does not\n",
		result == 0 ? "PASS" : "FAIL");
	if (result != 0)
		failures++;

	close(sender);
	close(receiver);
	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A connection to a link-local address that no neighbor answers for starts
 * like any other: the neighbor solicitation is sent on the interface, there
 * need not be a route for multicast. Before, the first connect() failed at
 * once with ENETUNREACH, and later ones waited for a neighbor that was never
 * asked for.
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


int
main()
{
	// find an interface with a link-local address
	unsigned int index = 0;
	struct ifaddrs* addresses;
	if (getifaddrs(&addresses) != 0) {
		printf("FAIL: getifaddrs(): %s\n", strerror(errno));
		return 1;
	}
	for (struct ifaddrs* address = addresses; address != NULL;
			address = address->ifa_next) {
		if (address->ifa_addr == NULL
			|| address->ifa_addr->sa_family != AF_INET6
			|| (address->ifa_flags & IFF_LOOPBACK) != 0)
			continue;
		struct sockaddr_in6* address6 = (struct sockaddr_in6*)address->ifa_addr;
		if (IN6_IS_ADDR_LINKLOCAL(&address6->sin6_addr)) {
			index = if_nametoindex(address->ifa_name);
			break;
		}
	}
	freeifaddrs(addresses);
	if (index == 0) {
		printf("SKIP: no interface with a link-local address\n");
		return 0;
	}

	int failures = 0;
	for (int round = 0; round < 2; round++) {
		struct sockaddr_in6 target;
		memset(&target, 0, sizeof(target));
		target.sin6_family = AF_INET6;
		target.sin6_port = htons(1337);
		// a different unused address each run, so that no neighbor entry
		// is left from an earlier one
		inet_pton(AF_INET6, "fe80::bad:0", &target.sin6_addr);
		target.sin6_addr.s6_addr[14] = (getpid() >> 8) & 0xff;
		target.sin6_addr.s6_addr[15] = (getpid() + round) & 0xff;
		target.sin6_scope_id = index;

		int fd = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
		int result = connect(fd, (struct sockaddr*)&target, sizeof(target));
		int error = errno;
		int ok = result < 0 && error == EINPROGRESS;
		printf("%s: connect() to an unanswered link-local address, round %d:"
			" %s\n", ok ? "PASS" : "FAIL", round + 1,
			result == 0 ? "connected" : strerror(error));
		if (!ok)
			failures++;
		close(fd);
	}

	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * getifaddrs() gives link-local IPv6 addresses their interface's index as
 * scope ID, so they can be used (bind(), connect()) as returned.
 */


#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>


int
main()
{
	struct ifaddrs* addresses;
	struct ifaddrs* current;
	int failures = 0;
	int linkLocal = 0;

	if (getifaddrs(&addresses) != 0) {
		printf("FAIL: getifaddrs()\n");
		return 1;
	}

	for (current = addresses; current != NULL; current = current->ifa_next) {
		struct sockaddr_in6* address;
		char string[INET6_ADDRSTRLEN];
		unsigned int index;

		if (current->ifa_addr == NULL
			|| current->ifa_addr->sa_family != AF_INET6) {
			continue;
		}
		address = (struct sockaddr_in6*)current->ifa_addr;
		inet_ntop(AF_INET6, &address->sin6_addr, string, sizeof(string));
		index = if_nametoindex(current->ifa_name);

		if (IN6_IS_ADDR_LINKLOCAL(&address->sin6_addr)) {
			int ok = address->sin6_scope_id == index && index != 0;
			linkLocal++;
			printf("%s: %s %s scope %u (interface index %u)\n",
				ok ? "PASS" : "FAIL", current->ifa_name, string,
				(unsigned int)address->sin6_scope_id, index);
			if (!ok)
				failures++;
		} else {
			int ok = address->sin6_scope_id == 0;
			printf("%s: %s %s is global, scope %u\n", ok ? "PASS" : "FAIL",
				current->ifa_name, string,
				(unsigned int)address->sin6_scope_id);
			if (!ok)
				failures++;
		}
	}
	freeifaddrs(addresses);

	if (linkLocal == 0)
		printf("note: no link-local IPv6 address configured\n");
	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

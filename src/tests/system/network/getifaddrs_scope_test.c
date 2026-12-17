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
	if (getifaddrs(&addresses) != 0) {
		printf("FAIL: getifaddrs()\n");
		return 1;
	}

	int failures = 0;
	int linkLocal = 0;
	for (struct ifaddrs* current = addresses; current != NULL;
			current = current->ifa_next) {
		if (current->ifa_addr == NULL
			|| current->ifa_addr->sa_family != AF_INET6) {
			continue;
		}
		struct sockaddr_in6* address = (struct sockaddr_in6*)current->ifa_addr;
		char string[INET6_ADDRSTRLEN];
		inet_ntop(AF_INET6, &address->sin6_addr, string, sizeof(string));
		unsigned int index = if_nametoindex(current->ifa_name);

		if (IN6_IS_ADDR_LINKLOCAL(&address->sin6_addr)) {
			linkLocal++;
			int ok = address->sin6_scope_id == index && index != 0;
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

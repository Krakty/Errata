/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	getaddrinfo() with AI_ADDRCONFIG must not return IPv6 addresses when
	the only IPv6 address of the host is link-local (#1594).

	Every interface with IPv6 enabled has a link-local address, which cannot
	reach anything beyond the link. AI_ADDRCONFIG counted it as IPv6 being
	configured, so a host on an IPv4-only network was given the AAAA records
	of a dual-stack name too, and BNetworkAddress, which prefers IPv6, picked
	one it could not connect to.

	The test name must be in the hosts file with one AAAA and one A record:
		2001:db8:1::1	addrconfig-dualstack.test
		192.0.2.1	addrconfig-dualstack.test
	(/boot/system/settings/network/hosts). Say what the host has as the
	second argument: "ipv6" if an interface that is up and not loopback has
	an IPv6 address that is not link-local (IPv6 results are expected), or
	"no-ipv6" if it has not (none are expected). Without it the test goes
	by the addresses getifaddrs() reports, which is what getaddrinfo()
	uses, so it cannot tell when getifaddrs() leaves an address out.

	To have only a link-local IPv6 address in QEMU, use
	"-netdev user,ipv6=off"; with QEMU's default user network the guest
	also configures a fec0:: address and IPv6 results are expected.

	Usage: getaddrinfo_addrconfig_linklocal_test [name [ipv6|no-ipv6]]
	Exit status: 0 pass, 1 fail, 2 skipped (name not set up).
*/


#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static int
lookup(const char* name, int flags, int* _inet, int* _inet6)
{
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	struct addrinfo* info;
	int error;

	*_inet = *_inet6 = 0;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = flags;
	error = getaddrinfo(name, "443", &hints, &result);
	if (error != 0) {
		printf("getaddrinfo(%s, %s): %s\n", name,
			(flags & AI_ADDRCONFIG) != 0 ? "AI_ADDRCONFIG" : "0",
			gai_strerror(error));
		return error;
	}
	for (info = result; info != NULL; info = info->ai_next) {
		if (info->ai_family == AF_INET)
			(*_inet)++;
		else if (info->ai_family == AF_INET6)
			(*_inet6)++;
	}
	printf("getaddrinfo(%s, %s): %d IPv4, %d IPv6\n", name,
		(flags & AI_ADDRCONFIG) != 0 ? "AI_ADDRCONFIG" : "0", *_inet, *_inet6);
	freeaddrinfo(result);
	return 0;
}


int
main(int argc, char** argv)
{
	const char* name = argc > 1 ? argv[1] : "addrconfig-dualstack.test";
	struct ifaddrs* addresses;
	struct ifaddrs* current;
	char buffer[INET6_ADDRSTRLEN];
	int haveInet = 0;
	int haveInet6 = 0;
	int haveLinkLocal = 0;
	int inet;
	int inet6;
	int error;

	if (lookup(name, 0, &inet, &inet6) != 0 || inet == 0 || inet6 == 0) {
		printf("SKIP: %s needs an A and an AAAA record in the hosts file\n",
			name);
		return 2;
	}

	if (getifaddrs(&addresses) != 0) {
		printf("FAIL: getifaddrs()\n");
		return 1;
	}
	for (current = addresses; current != NULL; current = current->ifa_next) {
		if (current->ifa_addr == NULL || (current->ifa_flags & IFF_UP) == 0
			|| (current->ifa_flags & IFF_LOOPBACK) != 0)
			continue;
		if (current->ifa_addr->sa_family == AF_INET) {
			haveInet = 1;
			printf("%s: %s\n", current->ifa_name, inet_ntop(AF_INET,
				&((struct sockaddr_in*)current->ifa_addr)->sin_addr, buffer,
				sizeof(buffer)));
		} else if (current->ifa_addr->sa_family == AF_INET6) {
			struct in6_addr* address
				= &((struct sockaddr_in6*)current->ifa_addr)->sin6_addr;
			if (IN6_IS_ADDR_LINKLOCAL(address))
				haveLinkLocal = 1;
			else
				haveInet6 = 1;
			printf("%s: %s\n", current->ifa_name, inet_ntop(AF_INET6,
				address, buffer, sizeof(buffer)));
		}
	}
	freeifaddrs(addresses);
	printf("IPv4 address: %s, IPv6 address beyond link-local: %s, "
		"link-local: %s\n", haveInet ? "yes" : "no", haveInet6 ? "yes" : "no",
		haveLinkLocal ? "yes" : "no");
	if (!haveLinkLocal || haveInet6) {
		printf("note: the case this test is for needs a link-local address "
			"as the only IPv6 address\n");
	}

	if (argc > 2) {
		int expected = strcmp(argv[2], "ipv6") == 0;
		printf("stated: %s\n", argv[2]);
		if (expected != haveInet6) {
			printf("note: getifaddrs() %s such an address\n",
				haveInet6 ? "reports" : "does not report");
		}
		haveInet6 = expected;
	}

	error = lookup(name, AI_ADDRCONFIG, &inet, &inet6);
	if (!haveInet && !haveInet6) {
		check(error != 0, "no result without any configured address");
	} else {
		check(error == 0, "the lookup succeeds");
		check((inet > 0) == (haveInet != 0),
			"IPv4 results only with an IPv4 address");
		check((inet6 > 0) == (haveInet6 != 0),
			"IPv6 results only with an IPv6 address beyond link-local");
	}

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}

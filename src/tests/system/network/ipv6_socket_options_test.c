/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * IPv6 socket options of RFC 3493 5.2 (IPV6_MULTICAST_LOOP, IPV6_MULTICAST_IF
 * with an interface index), and bind() to an address that is not local.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s (%s)\n", condition ? "PASS" : "FAIL", what,
		condition ? "ok" : strerror(errno));
	if (!condition)
		sFailures++;
}


static int
get_int(int fd, int option)
{
	int value = -1;
	socklen_t length = sizeof(value);
	if (getsockopt(fd, IPPROTO_IPV6, option, &value, &length) != 0)
		return -1;
	return value;
}


static int
set_int(int fd, int option, int value)
{
	return setsockopt(fd, IPPROTO_IPV6, option, &value, sizeof(value));
}


int
main()
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);

	// IPV6_MULTICAST_LOOP
	check(get_int(fd, IPV6_MULTICAST_LOOP) == 1,
		"IPV6_MULTICAST_LOOP defaults to 1");
	check(set_int(fd, IPV6_MULTICAST_LOOP, 0) == 0,
		"IPV6_MULTICAST_LOOP can be set to 0");
	check(get_int(fd, IPV6_MULTICAST_LOOP) == 0,
		"IPV6_MULTICAST_LOOP reads back 0");
	check(set_int(fd, IPV6_MULTICAST_LOOP, 1) == 0
			&& get_int(fd, IPV6_MULTICAST_LOOP) == 1,
		"IPV6_MULTICAST_LOOP can be set to 1 again");
	errno = 0;
	check(set_int(fd, IPV6_MULTICAST_LOOP, 2) != 0 && errno == EINVAL,
		"IPV6_MULTICAST_LOOP rejects 2 with EINVAL");

	// IPV6_MULTICAST_IF by interface index
	unsigned int loopIndex = if_nametoindex("loop");
	check(loopIndex != 0, "the loop interface has an index");
	check(set_int(fd, IPV6_MULTICAST_IF, 0) == 0,
		"IPV6_MULTICAST_IF 0 selects the default interface");
	check(get_int(fd, IPV6_MULTICAST_IF) == 0,
		"IPV6_MULTICAST_IF reads back 0");
	check(set_int(fd, IPV6_MULTICAST_IF, (int)loopIndex) == 0,
		"IPV6_MULTICAST_IF takes the loop interface's index");
	check(get_int(fd, IPV6_MULTICAST_IF) == (int)loopIndex,
		"IPV6_MULTICAST_IF reads back the loop interface's index");
	errno = 0;
	check(set_int(fd, IPV6_MULTICAST_IF, 100000) != 0
			&& errno == EADDRNOTAVAIL,
		"IPV6_MULTICAST_IF rejects an unknown index with EADDRNOTAVAIL");

	// Unicast sending is not affected by IPV6_MULTICAST_IF.
	int receiver = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 address;
	memset(&address, 0, sizeof(address));
	address.sin6_family = AF_INET6;
	address.sin6_addr = in6addr_loopback;
	socklen_t length = sizeof(address);
	bind(receiver, (struct sockaddr*)&address, sizeof(address));
	getsockname(receiver, (struct sockaddr*)&address, &length);
	check(sendto(fd, "x", 1, 0, (struct sockaddr*)&address, length) == 1,
		"sendto() ::1 with IPV6_MULTICAST_IF set");
	close(receiver);
	close(fd);

	// bind() to an address that is not local
	fd = socket(AF_INET6, SOCK_STREAM, 0);
	memset(&address, 0, sizeof(address));
	address.sin6_family = AF_INET6;
	inet_pton(AF_INET6, "2001:db8::4242", &address.sin6_addr);
	errno = 0;
	check(bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0
			&& errno == EADDRNOTAVAIL,
		"bind() to a foreign address fails with EADDRNOTAVAIL");
	close(fd);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	UDP sockets bound to the same port of two different local addresses,
	without SO_REUSEADDR: both binds must succeed, as in BSD and Linux, and a
	datagram must reach the socket of the address it was sent to. A bind to
	the wildcard address, or to the same address again, must still fail with
	EADDRINUSE, in either order. Checked for IPv4 (127.0.0.1 and the first
	other address of an interface) and IPv6 (::1 and the first link-local
	address). A family without a second address is skipped.
	The DHCPv6 clients of two interfaces bind to port 546 of their own
	link-local addresses; the second one failed with EADDRINUSE.
	Prints PASS or FAIL lines and "N failures"; exits with 1 on a failure.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int ok, const char* family, const char* what)
{
	printf("%s %s: %s\n", ok ? "PASS" : "FAIL", family, what);
	if (!ok)
		sFailures++;
}


static socklen_t
address_length(const struct sockaddr_storage* address)
{
	return address->ss_family == AF_INET
		? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
}


static void
set_port(struct sockaddr_storage* address, unsigned short port)
{
	if (address->ss_family == AF_INET)
		((struct sockaddr_in*)address)->sin_port = htons(port);
	else
		((struct sockaddr_in6*)address)->sin6_port = htons(port);
}


static void
make_wildcard(int family, struct sockaddr_storage* address)
{
	memset(address, 0, sizeof(*address));
	address->ss_family = family;
	if (family == AF_INET) {
		((struct sockaddr_in*)address)->sin_len = sizeof(struct sockaddr_in);
		((struct sockaddr_in*)address)->sin_addr.s_addr = htonl(INADDR_ANY);
	} else {
		((struct sockaddr_in6*)address)->sin6_len
			= sizeof(struct sockaddr_in6);
		((struct sockaddr_in6*)address)->sin6_addr = in6addr_any;
	}
}


/*!	Returns a socket bound to \a address, port \a port, or -1 with errno. */
static int
bound_socket(const struct sockaddr_storage* address, unsigned short port)
{
	struct sockaddr_storage local = *address;
	set_port(&local, port);
	int fd = socket(address->ss_family, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr*)&local, address_length(&local)) != 0) {
		int error = errno;
		close(fd);
		errno = error;
		return -1;
	}
	return fd;
}


/*!	Finds the loopback address and another address of \a family. */
static int
find_addresses(int family, struct sockaddr_storage* loopback,
	struct sockaddr_storage* other)
{
	struct ifaddrs* list;
	if (getifaddrs(&list) != 0)
		return 0;

	int haveLoopback = 0, haveOther = 0;
	for (struct ifaddrs* entry = list; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != family)
			continue;
		struct sockaddr_storage address;
		memset(&address, 0, sizeof(address));
		memcpy(&address, entry->ifa_addr, family == AF_INET
			? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6));

		int isLoopback;
		if (family == AF_INET) {
			isLoopback = ((struct sockaddr_in*)&address)->sin_addr.s_addr
				== htonl(INADDR_LOOPBACK);
		} else {
			struct sockaddr_in6* address6 = (struct sockaddr_in6*)&address;
			isLoopback = IN6_IS_ADDR_LOOPBACK(&address6->sin6_addr);
			if (!isLoopback && !IN6_IS_ADDR_LINKLOCAL(&address6->sin6_addr))
				continue;
			if (!isLoopback && address6->sin6_scope_id == 0)
				address6->sin6_scope_id = if_nametoindex(entry->ifa_name);
		}

		if (isLoopback && !haveLoopback) {
			*loopback = address;
			haveLoopback = 1;
		} else if (!isLoopback && !haveOther) {
			*other = address;
			haveOther = 1;
		}
	}
	freeifaddrs(list);
	return haveLoopback && haveOther;
}


static void
test_family(int family, unsigned short port)
{
	const char* name = family == AF_INET ? "IPv4" : "IPv6";
	struct sockaddr_storage first, second, wildcard;
	if (!find_addresses(family, &first, &second)) {
		printf("SKIP %s: no second local address\n", name);
		return;
	}
	make_wildcard(family, &wildcard);

	// Two different addresses, the same port.
	int a = bound_socket(&first, port);
	check(a >= 0, name, "bind the first address");
	int b = bound_socket(&second, port);
	check(b >= 0, name, "bind the same port of a second address");
	if (b < 0)
		printf("  bind: %s\n", strerror(errno));

	// The same address again, and the wildcard address, still conflict.
	int c = bound_socket(&first, port);
	check(c < 0 && errno == EADDRINUSE, name,
		"the same address again fails with EADDRINUSE");
	if (c >= 0)
		close(c);
	c = bound_socket(&wildcard, port);
	check(c < 0 && errno == EADDRINUSE, name,
		"the wildcard address fails with EADDRINUSE");
	if (c >= 0)
		close(c);

	// A datagram reaches the socket of the address it was sent to.
	if (a >= 0 && b >= 0) {
		int sender = socket(family, SOCK_DGRAM, 0);
		struct sockaddr_storage target = second;
		set_port(&target, port);
		const char message[] = "to the second";
		sendto(sender, message, sizeof(message), 0,
			(struct sockaddr*)&target, address_length(&target));
		close(sender);

		struct timeval timeout = { 2, 0 };
		setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		char buffer[64];
		ssize_t received = recv(b, buffer, sizeof(buffer), 0);
		check(received == (ssize_t)sizeof(message)
				&& memcmp(buffer, message, sizeof(message)) == 0,
			name, "the second address's socket gets its datagram");
		timeout.tv_sec = 0;
		timeout.tv_usec = 200000;
		setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		received = recv(a, buffer, sizeof(buffer), 0);
		check(received < 0, name, "the first address's socket gets nothing");
	}
	if (a >= 0)
		close(a);
	if (b >= 0)
		close(b);

	// The wildcard address first, then a specific one.
	a = bound_socket(&wildcard, port + 1);
	check(a >= 0, name, "bind the wildcard address");
	b = bound_socket(&second, port + 1);
	check(b < 0 && errno == EADDRINUSE, name,
		"a specific address after the wildcard fails with EADDRINUSE");
	if (a >= 0)
		close(a);
	if (b >= 0)
		close(b);
}


int
main(void)
{
	unsigned short port = 20000 + getpid() % 20000;
	test_family(AF_INET, port);
	test_family(AF_INET6, port + 2);
	printf("%d failures\n", sFailures);
	return sFailures != 0;
}

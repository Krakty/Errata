/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * An address added to an interface that is already up (as IPv6 link-local
 * addresses are) gets the routes for its network, and loses them again when
 * it is removed. Must be run as root; uses the loop interface.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s (%s)\n", condition ? "PASS" : "FAIL", what,
		strerror(errno));
	if (!condition)
		sFailures++;
}


static void
set_address(struct sockaddr_storage* storage, const char* string)
{
	struct sockaddr_in6* address = (struct sockaddr_in6*)storage;
	memset(storage, 0, sizeof(*storage));
	address->sin6_family = AF_INET6;
	address->sin6_len = sizeof(struct sockaddr_in6);
	inet_pton(AF_INET6, string, &address->sin6_addr);
}


static int
try_connect(const char* string)
{
	struct sockaddr_storage address;
	set_address(&address, string);
	((struct sockaddr_in6*)&address)->sin6_port = htons(9);
		// nothing listens there; reachable means EINPROGRESS or
		// ECONNREFUSED
	// (a TCP connect() needs a route at once, UDP does not)
	int fd = socket(AF_INET6, SOCK_STREAM, 0);
	fcntl(fd, F_SETFL, O_NONBLOCK);
	errno = 0;
	int result = connect(fd, (struct sockaddr*)&address,
		sizeof(struct sockaddr_in6));
	if (result != 0 && (errno == EINPROGRESS || errno == ECONNREFUSED))
		result = 0;
	int error = errno;
	close(fd);
	errno = error;
	return result;
}


int
main()
{
	if (geteuid() != 0) {
		printf("FAIL: must be run as root\n");
		return 1;
	}

	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	struct ifaliasreq request;
	memset(&request, 0, sizeof(request));
	strlcpy(request.ifra_name, "loop", IF_NAMESIZE);
	set_address(&request.ifra_addr, "fd00:4242::1");
	set_address(&request.ifra_mask, "ffff:ffff:ffff:ffff::");

	check(try_connect("fd00:4242::2") != 0 && errno == ENETUNREACH,
		"before: fd00:4242::/64 is unreachable");

	errno = 0;
	if (ioctl(fd, SIOCAIFADDR, &request, sizeof(request)) != 0) {
		check(0, "add fd00:4242::1/64 to loop");
		return 1;
	}

	errno = 0;
	check(try_connect("fd00:4242::2") == 0,
		"with the address: fd00:4242::/64 is reachable");
	errno = 0;
	check(try_connect("fd00:4242::1") == 0,
		"with the address: fd00:4242::1 itself is reachable");

	struct ifreq remove;
	memset(&remove, 0, sizeof(remove));
	strlcpy(remove.ifr_name, "loop", IF_NAMESIZE);
	memcpy(&remove.ifr_addr, &request.ifra_addr, sizeof(struct sockaddr_in6));
	errno = 0;
	check(ioctl(fd, SIOCDIFADDR, &remove, sizeof(remove)) == 0,
		"remove the address");

	check(try_connect("fd00:4242::2") != 0 && errno == ENETUNREACH,
		"after: fd00:4242::/64 is unreachable again");

	close(fd);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

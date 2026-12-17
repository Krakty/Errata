/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Every interface that can do IPv6 has a route for ff00::/8 once it is up,
 * without one being added by hand, so multicast can be sent on it. The route
 * belongs to one of the interface's IPv6 addresses; it stays when other
 * addresses are added and removed, and also when the address it belongs to
 * is removed while the interface has another one.
 *
 * Must be run as root: it adds fd00:4243::1/64 to the first non-loopback
 * IPv6 interface, and removes and re-adds that interface's link-local
 * address.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>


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
is_multicast_route(const route_entry& route)
{
	if (route.destination == NULL || route.mask == NULL
		|| route.destination->sa_family != AF_INET6
		|| (route.flags & (RTF_GATEWAY | RTF_HOST)) != 0)
		return 0;

	const struct sockaddr_in6* destination
		= (const struct sockaddr_in6*)route.destination;
	const struct sockaddr_in6* mask = (const struct sockaddr_in6*)route.mask;
	static const uint8_t kPrefix[16] = { 0xff };
	return memcmp(&destination->sin6_addr, kPrefix, 16) == 0
		&& memcmp(&mask->sin6_addr, kPrefix, 16) == 0;
}


/*!	Returns the number of ff00::/8 routes through \a name. */
static int
count_multicast_routes(int fd, const char* name)
{
	struct ifconf config;
	config.ifc_len = sizeof(config.ifc_value);
	if (ioctl(fd, SIOCGRTSIZE, &config, sizeof(struct ifconf)) < 0)
		return -1;

	int size = config.ifc_value;
	if (size == 0)
		return 0;

	void* buffer = malloc(size);
	config.ifc_len = size;
	config.ifc_buf = buffer;
	if (ioctl(fd, SIOCGRTTABLE, &config, sizeof(struct ifconf)) < 0) {
		free(buffer);
		return -1;
	}

	int count = 0;
	struct ifreq* entry = (struct ifreq*)buffer;
	struct ifreq* end = (struct ifreq*)((uint8_t*)buffer + size);
	while (entry < end) {
		const route_entry& route = entry->ifr_route;
		if (strcmp(entry->ifr_name, name) == 0 && is_multicast_route(route))
			count++;

		int addressSize = 0;
		if (route.destination != NULL)
			addressSize += route.destination->sa_len;
		if (route.mask != NULL)
			addressSize += route.mask->sa_len;
		if (route.gateway != NULL)
			addressSize += route.gateway->sa_len;
		entry = (struct ifreq*)((uint8_t*)entry + IF_NAMESIZE
			+ sizeof(route_entry) + addressSize);
	}

	free(buffer);
	return count;
}


static int
find_interface(char* name, struct sockaddr_in6* linkLocal)
{
	struct ifaddrs* addresses;
	if (getifaddrs(&addresses) != 0)
		return 0;

	int found = 0;
	for (struct ifaddrs* entry = addresses; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET6
			|| (entry->ifa_flags & IFF_LOOPBACK) != 0
			|| (entry->ifa_flags & IFF_UP) == 0
			|| !IN6_IS_ADDR_LINKLOCAL(
				&((const struct sockaddr_in6*)entry->ifa_addr)->sin6_addr))
			continue;
		strlcpy(name, entry->ifa_name, IF_NAMESIZE);
		memcpy(linkLocal, entry->ifa_addr, sizeof(*linkLocal));
		found = 1;
		break;
	}
	freeifaddrs(addresses);
	return found;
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
add_address(int fd, const char* name, const struct sockaddr_in6* address)
{
	struct ifaliasreq request;
	memset(&request, 0, sizeof(request));
	strlcpy(request.ifra_name, name, IF_NAMESIZE);
	memcpy(&request.ifra_addr, address, sizeof(*address));
	set_address(&request.ifra_mask, "ffff:ffff:ffff:ffff::");
	return ioctl(fd, SIOCAIFADDR, &request, sizeof(request));
}


static int
remove_address(int fd, const char* name, const struct sockaddr_in6* address)
{
	struct ifreq request;
	memset(&request, 0, sizeof(request));
	strlcpy(request.ifr_name, name, IF_NAMESIZE);
	memcpy(&request.ifr_addr, address, sizeof(*address));
	return ioctl(fd, SIOCDIFADDR, &request, sizeof(request));
}


static int
can_send_multicast(const char* name)
{
	unsigned index = if_nametoindex(name);
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof(index));
	int loop = 0;
	setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop));

	struct sockaddr_storage group;
	set_address(&group, "ff05::4244");
	((struct sockaddr_in6*)&group)->sin6_port = htons(9);
	int result = sendto(fd, "PING", 4, 0, (struct sockaddr*)&group,
		sizeof(struct sockaddr_in6));
	int error = errno;
	close(fd);
	errno = error;
	return result == 4;
}


int
main()
{
	if (geteuid() != 0) {
		printf("FAIL: must be run as root\n");
		return 1;
	}

	char name[IF_NAMESIZE];
	struct sockaddr_in6 linkLocal;
	if (!find_interface(name, &linkLocal)) {
		printf("SKIP: no IPv6 interface with a link-local address besides "
			"loop\n");
		return 0;
	}
	char string[INET6_ADDRSTRLEN];
	inet_ntop(AF_INET6, &linkLocal.sin6_addr, string, sizeof(string));
	printf("interface %s, link-local address %s\n", name, string);

	int fd = socket(AF_INET6, SOCK_DGRAM, 0);

	check(count_multicast_routes(fd, name) == 1,
		"the interface has one ff00::/8 route");
	check(can_send_multicast(name), "multicast can be sent on it");

	struct sockaddr_storage other;
	set_address(&other, "fd00:4243::1");
	check(add_address(fd, name, (struct sockaddr_in6*)&other) == 0,
		"add fd00:4243::1/64");
	check(count_multicast_routes(fd, name) == 1,
		"still one ff00::/8 route");

	check(remove_address(fd, name, &linkLocal) == 0,
		"remove the link-local address");
	check(count_multicast_routes(fd, name) == 1,
		"still one ff00::/8 route (moved to fd00:4243::1)");
	check(can_send_multicast(name), "multicast can still be sent");

	check(add_address(fd, name, &linkLocal) == 0,
		"add the link-local address again");
	check(count_multicast_routes(fd, name) == 1,
		"still one ff00::/8 route");

	check(remove_address(fd, name, (struct sockaddr_in6*)&other) == 0,
		"remove fd00:4243::1");
	check(count_multicast_routes(fd, name) == 1,
		"still one ff00::/8 route (moved back to the link-local address)");
	check(can_send_multicast(name), "multicast can still be sent");

	close(fd);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

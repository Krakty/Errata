/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A socket bound to a multicast group address, as mDNS responders bind to
 * 224.0.0.251:5353 and [ff02::fb]:5353, sends from an address of the
 * outgoing interface: a multicast source address is invalid, and every
 * receiver, this host included, drops such a datagram.
 *
 * The sender binds to the group and port, the receiver to the wildcard
 * address and the same port, and both join the group. The receiver must get
 * the sender's datagram (IP_MULTICAST_LOOP is on by default), from a source
 * address that is not a multicast address. IPv4 and IPv6; a family without
 * a multicast route is skipped.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static const char* kGroup4 = "239.255.0.43";
static const char* kGroup6 = "ff05::4243";
static const unsigned short kPort = 5354;


static int
make_socket(int family)
{
	int fd = socket(family, SOCK_DGRAM, 0);
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
	return fd;
}


static unsigned int
first_multicast_interface(void)
{
	struct if_nameindex* interfaces = if_nameindex();
	unsigned int index = 0;
	for (struct if_nameindex* i = interfaces; i != NULL && i->if_index != 0;
			i++) {
		if (strcmp(i->if_name, "loop") != 0) {
			index = i->if_index;
			break;
		}
	}
	if_freenameindex(interfaces);
	return index;
}


/*!	Returns 1 on pass, 0 on failure, -1 to skip. */
static int
check(int family)
{
	const char* name = family == AF_INET ? "IPv4" : "IPv6";
	struct sockaddr_storage groupStorage, anyStorage;
	memset(&groupStorage, 0, sizeof(groupStorage));
	memset(&anyStorage, 0, sizeof(anyStorage));
	socklen_t length;
	unsigned int interface = 0;

	if (family == AF_INET) {
		struct sockaddr_in* group = (struct sockaddr_in*)&groupStorage;
		struct sockaddr_in* any = (struct sockaddr_in*)&anyStorage;
		group->sin_family = any->sin_family = AF_INET;
		group->sin_port = any->sin_port = htons(kPort);
		group->sin_addr.s_addr = inet_addr(kGroup4);
		any->sin_addr.s_addr = htonl(INADDR_ANY);
		length = sizeof(struct sockaddr_in);
	} else {
		struct sockaddr_in6* group = (struct sockaddr_in6*)&groupStorage;
		struct sockaddr_in6* any = (struct sockaddr_in6*)&anyStorage;
		group->sin6_family = any->sin6_family = AF_INET6;
		group->sin6_port = any->sin6_port = htons(kPort);
		inet_pton(AF_INET6, kGroup6, &group->sin6_addr);
		any->sin6_addr = in6addr_any;
		length = sizeof(struct sockaddr_in6);
		interface = first_multicast_interface();
		if (interface == 0) {
			printf("SKIP: %s: no interface besides loop\n", name);
			return -1;
		}
	}

	int receiver = make_socket(family);
	int sender = make_socket(family);
	if (bind(receiver, (struct sockaddr*)&anyStorage, length) != 0
		|| bind(sender, (struct sockaddr*)&groupStorage, length) != 0) {
		printf("FAIL: %s: bind(): %s\n", name, strerror(errno));
		return 0;
	}

	int fds[2] = { receiver, sender };
	for (int i = 0; i < 2; i++) {
		int status;
		if (family == AF_INET) {
			struct ip_mreq request;
			request.imr_multiaddr.s_addr = inet_addr(kGroup4);
			request.imr_interface.s_addr = htonl(INADDR_ANY);
			status = setsockopt(fds[i], IPPROTO_IP, IP_ADD_MEMBERSHIP,
				&request, sizeof(request));
		} else {
			struct ipv6_mreq request;
			inet_pton(AF_INET6, kGroup6, &request.ipv6mr_multiaddr);
			request.ipv6mr_interface = interface;
			status = setsockopt(fds[i], IPPROTO_IPV6, IPV6_JOIN_GROUP,
				&request, sizeof(request));
			setsockopt(fds[i], IPPROTO_IPV6, IPV6_MULTICAST_IF, &interface,
				sizeof(interface));
		}
		if (status != 0) {
			printf("FAIL: %s: joining the group: %s\n", name,
				strerror(errno));
			return 0;
		}
	}

	if (sendto(sender, "PING", 4, 0, (struct sockaddr*)&groupStorage, length)
			!= 4) {
		if (errno == ENETUNREACH) {
			printf("SKIP: %s: no route for multicast\n", name);
			return -1;
		}
		printf("FAIL: %s: sendto(): %s\n", name, strerror(errno));
		return 0;
	}

	struct pollfd pollFD = { receiver, POLLIN, 0 };
	if (poll(&pollFD, 1, 1000) != 1) {
		printf("FAIL: %s: the datagram from the group-bound socket did not "
			"arrive\n", name);
		return 0;
	}
	char buffer[16];
	struct sockaddr_storage from;
	socklen_t fromLength = sizeof(from);
	if (recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr*)&from,
			&fromLength) != 4) {
		printf("FAIL: %s: recvfrom(): %s\n", name, strerror(errno));
		return 0;
	}

	char text[INET6_ADDRSTRLEN];
	int multicast;
	unsigned short port;
	if (family == AF_INET) {
		struct sockaddr_in* source = (struct sockaddr_in*)&from;
		inet_ntop(AF_INET, &source->sin_addr, text, sizeof(text));
		multicast = IN_MULTICAST(ntohl(source->sin_addr.s_addr));
		port = ntohs(source->sin_port);
	} else {
		struct sockaddr_in6* source = (struct sockaddr_in6*)&from;
		inet_ntop(AF_INET6, &source->sin6_addr, text, sizeof(text));
		multicast = IN6_IS_ADDR_MULTICAST(&source->sin6_addr);
		port = ntohs(source->sin6_port);
	}
	if (multicast || port != kPort) {
		printf("FAIL: %s: the datagram came from %s port %u\n", name, text,
			port);
		return 0;
	}
	printf("PASS: %s: the datagram arrived from %s port %u\n", name, text,
		port);
	close(sender);
	close(receiver);
	return 1;
}


int
main()
{
	int failures = 0;
	if (check(AF_INET) == 0)
		failures++;
	if (check(AF_INET6) == 0)
		failures++;
	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

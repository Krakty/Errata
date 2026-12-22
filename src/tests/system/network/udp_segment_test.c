/*
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int
test_segments(int family)
{
	struct sockaddr_storage storage = { 0 };
	struct sockaddr* address = (struct sockaddr*)&storage;
	socklen_t length;
	if (family == AF_INET) {
		struct sockaddr_in* in = (struct sockaddr_in*)address;
		length = sizeof(*in);
		in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	} else {
		struct sockaddr_in6* in = (struct sockaddr_in6*)address;
		length = sizeof(*in);
		in->sin6_addr = in6addr_loopback;
	}
	address->sa_family = family;
	address->sa_len = length;
	int receiver = socket(family, SOCK_DGRAM, 0);
	int sender = socket(family, SOCK_DGRAM, 0);
	if (receiver < 0 || sender < 0 || bind(receiver, address, length) != 0
		|| getsockname(receiver, address, &length) != 0
		|| connect(sender, address, length) != 0)
		return 1;

	char data[5101];
	char packet[sizeof(data)];
	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (char)(i * 31);

	int size = -1;
	if (setsockopt(sender, IPPROTO_UDP, UDP_SEGMENT, &size, sizeof(size)) == 0
		|| errno != EINVAL)
		return 1;

	// Include a short final datagram and then turn segmentation off.
	for (size = 1200; size >= 0; size -= 1200) {
		int actual = -1;
		socklen_t optionLength = sizeof(actual);
		if (setsockopt(sender, IPPROTO_UDP, UDP_SEGMENT, &size, sizeof(size)) != 0
			|| getsockopt(sender, IPPROTO_UDP, UDP_SEGMENT, &actual,
				&optionLength) != 0 || actual != size
			|| send(sender, data, sizeof(data), 0) != sizeof(data))
			return 1;
		size_t offset = 0;
		while (offset < sizeof(data)) {
			size_t expected = sizeof(data) - offset;
			if (size > 0 && expected > (size_t)size)
				expected = size;
			struct pollfd pfd = { receiver, POLLIN, 0 };
			if (poll(&pfd, 1, 3000) != 1
				|| recv(receiver, packet, sizeof(packet), 0) != (ssize_t)expected
				|| memcmp(packet, data + offset, expected) != 0)
				return 1;
			offset += expected;
		}
	}
	close(sender);
	close(receiver);
	return 0;
}


int
main(void)
{
	if (test_segments(AF_INET) || test_segments(AF_INET6)) {
		fprintf(stderr, "UDP segmentation failed, errno %d\n", errno);
		return 1;
	}
	puts("all checks passed");
	return 0;
}

/*
 * SPDX-License-Identifier: MIT
 *
 * An ICMP port-unreachable reply must quote a valid IPv4 header even
 * when the original datagram was delivered with checksum offload.
 */


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>


int
main(void)
{
	int receiver = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in address = { 0 };
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (bind(receiver, (struct sockaddr*)&address, length) != 0
		|| getsockname(receiver, (struct sockaddr*)&address, &length) != 0) {
		perror("bind receiver");
		return 1;
	}

	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	struct timeval timeout = { 2, 0 };
	if (connect(sender, (struct sockaddr*)&address, length) != 0
		|| setsockopt(sender, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0
		|| close(receiver) != 0 || send(sender, "a", 1, 0) != 1) {
		perror("send to closed port");
		return 1;
	}

	char byte;
	ssize_t result = recv(sender, &byte, sizeof(byte), 0);
	int error = errno;
	close(sender);
	if (result != -1 || error != ECONNREFUSED) {
		fprintf(stderr, "expected ECONNREFUSED, got %zd (%s)\n", result, strerror(error));
		return 1;
	}
	puts("closed loopback port reported ECONNREFUSED");
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	IPv6 packets that carry extension headers and are larger than the MTU
	must be fragmented as RFC 8200 section 4.5 says, and reassembled by the
	receiver: the headers up to and including the Routing header (else the
	Hop-by-Hop Options header) are repeated in every fragment, the Fragment
	header follows them, and everything else (Destination Options for the
	final destination and the upper layer header) is fragmented.

	Run it on two machines that share a link:

		receiver$ ipv6_fragment_exthdr_test receive
		sender$   ipv6_fragment_exthdr_test send <own address> <receiver's address> [<size>]

	The sender makes UDP datagrams of <size> bytes (default 3000) itself and
	sends each through a raw socket, behind these extension headers:

		0  none
		1  Destination Options
		2  Hop-by-Hop Options
		3  Hop-by-Hop Options, Destination Options
		4  Routing (no segments left), Destination Options
		5  Destination Options, Routing, Destination Options

	Case i goes to UDP port 7790 + i. The receiver exits with 0 once all six
	arrived unchanged, or with 1 after 20 seconds.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>


#define CASES 6

static const unsigned short kPort = 7790;
static const char* const kNames[CASES] = {
	"no extension header",
	"Destination Options",
	"Hop-by-Hop Options",
	"Hop-by-Hop Options, Destination Options",
	"Routing, Destination Options",
	"Destination Options, Routing, Destination Options"
};

enum { HOPOPTS = 0, UDP = 17, ROUTING = 43, DSTOPTS = 60 };

/* the headers of each case, in order; the UDP header follows */
static const int kHeaders[CASES][4] = {
	{ UDP, -1, -1, -1 },
	{ DSTOPTS, UDP, -1, -1 },
	{ HOPOPTS, UDP, -1, -1 },
	{ HOPOPTS, DSTOPTS, UDP, -1 },
	{ ROUTING, DSTOPTS, UDP, -1 },
	{ DSTOPTS, ROUTING, DSTOPTS, UDP }
};


static uint8_t
pattern(int testCase, size_t index)
{
	return (uint8_t)(index * 7 + testCase * 31 + (index >> 8));
}


static uint32_t
sum_bytes(const uint8_t* data, size_t length, uint32_t sum)
{
	size_t i;
	for (i = 0; i + 1 < length; i += 2)
		sum += (data[i] << 8) | data[i + 1];
	if (i < length)
		sum += data[i] << 8;
	return sum;
}


/*!	Writes the extension headers of \a testCase and a UDP datagram with
	\a size bytes of data to \a packet, returns the length.
*/
static size_t
build_packet(int testCase, const struct in6_addr* source,
	const struct in6_addr* destination, size_t size, uint8_t* packet)
{
	size_t length = 0;
	for (int i = 0; kHeaders[testCase][i] != UDP; i++) {
		// Eight bytes each: next header, length 0 (in units of 8 bytes beyond
		// the first 8), then for the options headers a PadN option of 6
		// bytes, for the Routing header type 0 with no segments left.
		uint8_t* header = packet + length;
		memset(header, 0, 8);
		header[0] = kHeaders[testCase][i + 1];
		if (kHeaders[testCase][i] != ROUTING) {
			header[2] = 1;
			header[3] = 4;
		}
		length += 8;
	}

	uint8_t* udp = packet + length;
	size_t udpLength = 8 + size;
	udp[0] = udp[1] = 0x30;
		// source port
	udp[2] = (kPort + testCase) >> 8;
	udp[3] = (kPort + testCase) & 0xff;
	udp[4] = udpLength >> 8;
	udp[5] = udpLength & 0xff;
	udp[6] = udp[7] = 0;
	for (size_t i = 0; i < size; i++)
		udp[8 + i] = pattern(testCase, i);

	// the checksum includes a pseudo header [RFC 8200 8.1]
	uint32_t sum = sum_bytes(source->s6_addr, 16, 0);
	sum = sum_bytes(destination->s6_addr, 16, sum);
	sum += udpLength + UDP;
	sum = sum_bytes(udp, udpLength, sum);
	while ((sum >> 16) != 0)
		sum = (sum & 0xffff) + (sum >> 16);
	uint16_t checksum = ~sum;
	if (checksum == 0)
		checksum = 0xffff;
	udp[6] = checksum >> 8;
	udp[7] = checksum & 0xff;

	return length + udpLength;
}


static int
send_packets(const char* sourceText, const char* destinationText, size_t size)
{
	struct sockaddr_in6 source;
	struct sockaddr_in6 destination;
	memset(&source, 0, sizeof(source));
	memset(&destination, 0, sizeof(destination));
	source.sin6_family = destination.sin6_family = AF_INET6;
	source.sin6_len = destination.sin6_len = sizeof(source);
	if (inet_pton(AF_INET6, sourceText, &source.sin6_addr) != 1
		|| inet_pton(AF_INET6, destinationText, &destination.sin6_addr) != 1) {
		fprintf(stderr, "not an IPv6 address\n");
		return 2;
	}

	uint8_t* packet = malloc(size + 64);
	if (packet == NULL)
		return 2;

	// Let the neighbor be resolved first: only so many packets wait for that
	int plain = socket(AF_INET6, SOCK_DGRAM, 0);
	destination.sin6_port = htons(kPort - 1);
	for (int i = 0; i < 3; i++) {
		sendto(plain, "hello", 5, 0, (struct sockaddr*)&destination,
			sizeof(destination));
		usleep(300000);
	}
	close(plain);
	destination.sin6_port = 0;

	int failures = 0;
	for (int testCase = 0; testCase < CASES; testCase++) {
		int fd = socket(AF_INET6, SOCK_RAW, kHeaders[testCase][0]);
		if (fd < 0 || bind(fd, (struct sockaddr*)&source, sizeof(source)) != 0) {
			printf("FAIL: case %d: raw socket for protocol %d: %s\n", testCase,
				kHeaders[testCase][0], strerror(errno));
			failures++;
			continue;
		}
		size_t length = build_packet(testCase, &source.sin6_addr,
			&destination.sin6_addr, size, packet);
		ssize_t sent = sendto(fd, packet, length, 0,
			(struct sockaddr*)&destination, sizeof(destination));
		if (sent != (ssize_t)length) {
			printf("FAIL: case %d (%s): sendto() of %zu bytes: %s\n", testCase,
				kNames[testCase], length, sent < 0 ? strerror(errno) : "short");
			failures++;
		} else {
			printf("sent case %d (%s): %zu bytes behind the IPv6 header\n",
				testCase, kNames[testCase], length);
		}
		close(fd);
		usleep(200000);
	}
	free(packet);
	return failures == 0 ? 0 : 1;
}


static int
receive_packets(void)
{
	struct pollfd fds[CASES];
	int arrived[CASES];
	int missing = CASES;
	int failures = 0;

	for (int i = 0; i < CASES; i++) {
		struct sockaddr_in6 address;
		memset(&address, 0, sizeof(address));
		address.sin6_family = AF_INET6;
		address.sin6_len = sizeof(address);
		address.sin6_port = htons(kPort + i);
		fds[i].fd = socket(AF_INET6, SOCK_DGRAM, 0);
		fds[i].events = POLLIN;
		arrived[i] = 0;
		if (fds[i].fd < 0
			|| bind(fds[i].fd, (struct sockaddr*)&address, sizeof(address)) != 0) {
			perror("bind");
			return 2;
		}
	}
	printf("waiting for %d datagrams\n", CASES);
	fflush(stdout);

	uint8_t* buffer = malloc(65536);
	time_t end = time(NULL) + 20;
	while (missing > 0 && time(NULL) < end) {
		if (poll(fds, CASES, 1000) <= 0)
			continue;
		for (int i = 0; i < CASES; i++) {
			if ((fds[i].revents & POLLIN) == 0)
				continue;
			struct sockaddr_in6 from;
			socklen_t fromLength = sizeof(from);
			ssize_t length = recvfrom(fds[i].fd, buffer, 65536, 0,
				(struct sockaddr*)&from, &fromLength);
			if (length < 0) {
				perror("recvfrom");
				continue;
			}
			ssize_t wrong = -1;
			for (ssize_t j = 0; j < length; j++) {
				if (buffer[j] != pattern(i, j)) {
					wrong = j;
					break;
				}
			}
			char text[INET6_ADDRSTRLEN];
			inet_ntop(AF_INET6, &from.sin6_addr, text, sizeof(text));
			if (wrong >= 0) {
				printf("FAIL: case %d (%s): %zd bytes from %s, wrong at %zd\n",
					i, kNames[i], length, text, wrong);
				failures++;
			} else {
				printf("PASS: case %d (%s): %zd bytes from %s\n", i, kNames[i],
					length, text);
			}
			if (!arrived[i]) {
				arrived[i] = 1;
				missing--;
			}
		}
	}

	for (int i = 0; i < CASES; i++) {
		if (!arrived[i]) {
			printf("FAIL: case %d (%s): nothing arrived\n", i, kNames[i]);
			failures++;
		}
	}
	printf("%s: %d failure(s)\n", failures == 0 ? "PASSED" : "FAILED", failures);
	return failures == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "receive") == 0)
		return receive_packets();
	if ((argc == 4 || argc == 5) && strcmp(argv[1], "send") == 0) {
		size_t size = argc == 5 ? strtoul(argv[4], NULL, 0) : 3000;
		if (size < 16 || size > 60000)
			return 2;
		return send_packets(argv[2], argv[3], size);
	}
	fprintf(stderr, "usage: %s receive\n       %s send <own address> "
		"<receiver's address> [<size>]\n", argv[0], argv[0]);
	return 2;
}

/*
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>


int
main(void)
{
	const size_t page = sysconf(_SC_PAGESIZE);
	char* data = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
		MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (data == MAP_FAILED || mprotect(data + page, page, PROT_NONE) != 0) {
		perror("map test pages");
		return 1;
	}

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in address = { 0 };
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (bind(fd, (struct sockaddr*)&address, length) != 0
		|| getsockname(fd, (struct sockaddr*)&address, &length) != 0) {
		perror("bind test socket");
		return 1;
	}

	// Exercise both a contiguous copy and a fault after a full page.
	int failures = 0;
	for (size_t size = 1; size <= page + 1; size += page) {
		ssize_t result = sendto(fd, data + page + 1 - size, size, 0,
			(struct sockaddr*)&address, length);
		if (result != -1 || errno != EFAULT) {
			fprintf(stderr, "%zu-byte send returned %zd, errno %d, expected "
				"EFAULT\n", size, result, errno);
			failures++;
		}
	}

	if (recv(fd, data, 1, MSG_DONTWAIT) != -1 || errno != EWOULDBLOCK) {
		fprintf(stderr, "unexpected datagram or receive error\n");
		return 1;
	}

	close(fd);
	munmap(data, 2 * page);
	if (failures != 0)
		return 1;
	puts("all checks passed");
	return 0;
}

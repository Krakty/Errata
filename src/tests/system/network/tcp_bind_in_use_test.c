/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Binding to an address a socket listens on fails with EADDRINUSE, also with
 * SO_REUSEADDR, and also when local connections to that address are still
 * closing.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int
reusable_socket()
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	return fd;
}


static int
check_bind_in_use(const struct sockaddr_in* address, const char* what)
{
	int fd = reusable_socket();
	int result = bind(fd, (const struct sockaddr*)address, sizeof(*address));
	int error = errno;
	close(fd);
	int ok = result < 0 && error == EADDRINUSE;
	printf("%s: %s: bind() %s\n", ok ? "PASS" : "FAIL", what,
		result == 0 ? "succeeded" : strerror(error));
	return ok ? 0 : 1;
}


int
main()
{
	int failures = 0;

	// A closing local connection from a socket bound to 127.0.0.1:<port>:
	// it stays in FIN_WAIT_2 while its peer's end is kept open.
	int other = reusable_socket();
	struct sockaddr_in otherAddress;
	memset(&otherAddress, 0, sizeof(otherAddress));
	otherAddress.sin_family = AF_INET;
	otherAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(otherAddress);
	bind(other, (struct sockaddr*)&otherAddress, sizeof(otherAddress));
	listen(other, 5);
	getsockname(other, (struct sockaddr*)&otherAddress, &length);

	int client = reusable_socket();
	struct sockaddr_in loopback;
	memset(&loopback, 0, sizeof(loopback));
	loopback.sin_family = AF_INET;
	loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(client, (struct sockaddr*)&loopback, sizeof(loopback));
	length = sizeof(loopback);
	getsockname(client, (struct sockaddr*)&loopback, &length);
	connect(client, (struct sockaddr*)&otherAddress, sizeof(otherAddress));
	int server = accept(other, NULL, NULL);
	close(client);
	usleep(100000);

	// A listener on that port, for all addresses: allowed with
	// SO_REUSEADDR, the connection is closing.
	int listener = reusable_socket();
	struct sockaddr_in address = loopback;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(listener, (struct sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 5) != 0) {
		printf("FAIL: listening on the port of a closing connection: %s\n",
			strerror(errno));
		return 1;
	}

	// The listener makes the port in use, the closing connection must not
	// hide it.
	failures += check_bind_in_use(&loopback,
		"listening, with a closing local connection on the port");

	close(server);
	close(other);
	close(listener);
	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

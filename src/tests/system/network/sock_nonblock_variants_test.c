/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Sockets created with SOCK_NONBLOCK (socket(), socketpair(), accept4())
 * must not block, just as sockets made non-blocking with fcntl().
 */


#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static void
timed_out(int signal)
{
	printf("FAIL: an operation on a SOCK_NONBLOCK socket blocked\n");
	exit(1);
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(10);

	// recv() on an empty UDP socket
	int udp = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(udp, (struct sockaddr*)&address, sizeof(address));
	char buffer[16];
	ssize_t bytes = recv(udp, buffer, sizeof(buffer), 0);
	check(bytes < 0 && errno == EWOULDBLOCK,
		"recv() on an empty SOCK_NONBLOCK UDP socket fails with EWOULDBLOCK");
	check((fcntl(udp, F_GETFL) & O_NONBLOCK) != 0,
		"the descriptor has O_NONBLOCK");
	close(udp);

	// accept() on a SOCK_NONBLOCK listener, and accept4(SOCK_NONBLOCK)
	int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	socklen_t length = sizeof(address);
	address.sin_port = 0;
	bind(listener, (struct sockaddr*)&address, sizeof(address));
	listen(listener, 1);
	getsockname(listener, (struct sockaddr*)&address, &length);
	int accepted = accept(listener, NULL, NULL);
	check(accepted < 0 && errno == EWOULDBLOCK,
		"accept() on a SOCK_NONBLOCK listener without connections fails with "
		"EWOULDBLOCK");

	// connect() on a SOCK_NONBLOCK socket
	int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	int result = connect(client, (struct sockaddr*)&address, sizeof(address));
	check(result == 0 || errno == EINPROGRESS,
		"connect() on a SOCK_NONBLOCK socket returns at once");
	usleep(100000);

	accepted = accept4(listener, NULL, NULL, SOCK_NONBLOCK);
	check(accepted >= 0, "accept4(SOCK_NONBLOCK) accepts the connection");
	if (accepted >= 0) {
		bytes = recv(accepted, buffer, sizeof(buffer), 0);
		check(bytes < 0 && errno == EWOULDBLOCK,
			"recv() on a socket from accept4(SOCK_NONBLOCK) fails with "
			"EWOULDBLOCK");
		close(accepted);
	}
	close(client);
	close(listener);

	// socketpair()
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) == 0) {
		bytes = recv(pair[0], buffer, sizeof(buffer), 0);
		check(bytes < 0 && errno == EWOULDBLOCK,
			"recv() on a SOCK_NONBLOCK socketpair fails with EWOULDBLOCK");
		close(pair[0]);
		close(pair[1]);
	} else
		check(0, "socketpair(SOCK_NONBLOCK)");

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

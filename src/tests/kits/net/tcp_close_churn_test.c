/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Opens and closes many short TCP connections over loopback, in the way
	short TLS connections end: the server sends its data and a FIN, the
	client reads to the end and closes, and the server resets the connection
	when it sees the client's FIN.

	A segment that reached a client endpoint after close() had freed it,
	but before the socket was released, released the socket's last
	reference a second time: the socket and its protocols were deleted
	while socket_free() still walked them (a GP fault in
	MulticastFilter<IPv4Multicast>::ClearStates() under ipv4_free()).

	With "blast", the server sends until the client closes with data still
	coming in, and resets the connection.

	Usage: tcp_close_churn_test [threads] [connections-per-thread]
		[blast | <server-address> [<port>]]
	A server elsewhere sends some data, then closes in its own ways.
	Passes if it comes back; the bug panics the kernel.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static struct sockaddr_in sAddress;
static int sListener;
static int sConnections;
static volatile int sErrors;
static int sBlast;


static void*
server_thread(void* data)
{
	while (true) {
		int fd = accept(sListener, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			return NULL;
		}

		char buffer[512];
		memset(buffer, 's', sizeof(buffer));
		if (sBlast) {
			// keep sending until the client resets the connection, so
			// that segments arrive while it closes
			char big[16384];
			memset(big, 'b', sizeof(big));
			while (send(fd, big, sizeof(big), 0) > 0)
				;
			close(fd);
			continue;
		}
		send(fd, buffer, sizeof(buffer), 0);
		shutdown(fd, SHUT_WR);

		// wait for the client's FIN, then reset the connection
		while (recv(fd, buffer, sizeof(buffer), 0) > 0)
			;
		struct linger linger = { 1, 0 };
		setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
		close(fd);
	}
	return NULL;
}


static void*
client_thread(void* data)
{
	for (int i = 0; i < sConnections; i++) {
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			sErrors++;
			continue;
		}
		if (connect(fd, (struct sockaddr*)&sAddress, sizeof(sAddress)) != 0) {
			sErrors++;
			close(fd);
			continue;
		}

		char buffer[512];
		if (sBlast) {
			// close with data still coming in
			recv(fd, buffer, sizeof(buffer), 0);
			close(fd);
			continue;
		}
		while (recv(fd, buffer, sizeof(buffer), 0) > 0)
			;
		close(fd);
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int threads = argc > 1 ? atoi(argv[1]) : 16;
	sConnections = argc > 2 ? atoi(argv[2]) : 500;
	sBlast = argc > 3 && strcmp(argv[3], "blast") == 0;
	signal(SIGPIPE, SIG_IGN);

	if (argc > 3 && !sBlast) {
		// a server elsewhere: <address> <port>
		memset(&sAddress, 0, sizeof(sAddress));
		sAddress.sin_family = AF_INET;
		sAddress.sin_addr.s_addr = inet_addr(argv[3]);
		sAddress.sin_port = htons(argc > 4 ? atoi(argv[4]) : 45991);
		goto clients;
	}

	sListener = socket(AF_INET, SOCK_STREAM, 0);
	int on = 1;
	setsockopt(sListener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	memset(&sAddress, 0, sizeof(sAddress));
	sAddress.sin_family = AF_INET;
	sAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(sListener, (struct sockaddr*)&sAddress, sizeof(sAddress)) != 0
		|| listen(sListener, 256) != 0) {
		perror("listen");
		return 1;
	}
	socklen_t length = sizeof(sAddress);
	getsockname(sListener, (struct sockaddr*)&sAddress, &length);

	pthread_t servers[8];
	for (int i = 0; i < 8; i++)
		pthread_create(&servers[i], NULL, server_thread, NULL);

clients:
	;
	pthread_t* clients = (pthread_t*)malloc(threads * sizeof(pthread_t));
	for (int i = 0; i < threads; i++)
		pthread_create(&clients[i], NULL, client_thread, NULL);
	for (int i = 0; i < threads; i++)
		pthread_join(clients[i], NULL);

	printf("%d connections, %d failed\n", threads * sConnections, sErrors);
	if (sErrors > threads * sConnections / 10) {
		printf("FAIL: too many connections failed\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}

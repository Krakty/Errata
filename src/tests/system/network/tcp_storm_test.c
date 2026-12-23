/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Opens and ends TCP connections over loopback in every way at once, for
	a given time: closed at once, reset (SO_LINGER 0), half closed, closed
	with data still coming in, closed while connecting, and never accepted
	(a listener with a small backlog that is closed with connections
	waiting, over and over). The servers end their side at random too.

	This is a stress test for the life time of TCP endpoints and their
	sockets: an endpoint that is released twice, or freed while a segment
	or timer still uses it, panics a KDEBUG kernel; one that is never
	released shows as sockets, endpoints and net buffers that are still
	there afterwards (KDL: sockets, tcp_endpoints, slabs).

	Usage: tcp_storm_test [seconds] [client-threads]
	Passes if it comes back and every descriptor could be closed.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>


enum { MODES = 6 };

static struct sockaddr_in sAddress;
	// the listener that accepts
static struct sockaddr_in sFullAddress;
	// the listener that never accepts
static int sListener;
static volatile int sFullListener = -1;
static pthread_mutex_t sFullLock = PTHREAD_MUTEX_INITIALIZER;
static volatile bool sQuit;
static volatile int sCloseErrors;
static volatile long sCounts[MODES];
static volatile long sAccepted;
static volatile long sRelistened;


static void
close_checked(int fd)
{
	if (close(fd) != 0)
		__sync_fetch_and_add(&sCloseErrors, 1);
}


static uint32_t
next_random(uint32_t* state)
{
	*state = *state * 1664525 + 1013904223;
	return *state >> 8;
}


static void
set_linger_reset(int fd)
{
	struct linger linger = { 1, 0 };
	setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
}


static int
make_listener(struct sockaddr_in* address, int backlog)
{
	int fd = -1;
	for (int attempt = 0; ; attempt++) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		int on = 1;
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
		if (fd >= 0 && bind(fd, (struct sockaddr*)address, sizeof(*address)) == 0
			&& listen(fd, backlog) == 0) {
			break;
		}
		if (attempt == 100) {
			perror("listener");
			exit(2);
		}
		if (fd >= 0)
			close(fd);
		usleep(10000);
	}
	socklen_t length = sizeof(*address);
	getsockname(fd, (struct sockaddr*)address, &length);
	return fd;
}


static void*
server_thread(void* data)
{
	uint32_t seed = (uint32_t)(uintptr_t)data * 2654435761u + 1;
	char buffer[16384];
	memset(buffer, 's', sizeof(buffer));

	while (!sQuit) {
		int fd = accept(sListener, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			break;
		}
		__sync_fetch_and_add(&sAccepted, 1);

		struct timeval timeout = { 0, 200000 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

		switch (next_random(&seed) % 5) {
			case 0:
				// close at once
				break;
			case 1:
				// read to the end (or for a while), then close
				while (recv(fd, buffer, sizeof(buffer), 0) > 0)
					;
				break;
			case 2:
				// send, then close with the peer's data unread
				send(fd, buffer, sizeof(buffer), MSG_NOSIGNAL);
				break;
			case 3:
				// reset
				send(fd, buffer, 100, MSG_NOSIGNAL);
				set_linger_reset(fd);
				break;
			case 4:
				// half close, then wait for the peer's end
				send(fd, buffer, 1000, MSG_NOSIGNAL);
				shutdown(fd, SHUT_WR);
				while (recv(fd, buffer, sizeof(buffer), 0) > 0)
					;
				break;
		}
		close_checked(fd);
	}
	return NULL;
}


/*!	Closes the listener that never accepts while connections wait in its
	backlog (and more are on their way), and makes a new one on the same port.
*/
static void*
relisten_thread(void* data)
{
	while (!sQuit) {
		usleep(20000);
		pthread_mutex_lock(&sFullLock);
		close_checked(sFullListener);
		sFullListener = make_listener(&sFullAddress, 2);
		pthread_mutex_unlock(&sFullLock);
		__sync_fetch_and_add(&sRelistened, 1);
	}
	return NULL;
}


static void*
client_thread(void* data)
{
	uint32_t seed = (uint32_t)(uintptr_t)data * 40503u + 7;
	char buffer[65536];
	memset(buffer, 'c', sizeof(buffer));

	while (!sQuit) {
		int mode = next_random(&seed) % MODES;
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			usleep(1000);
			continue;
		}
		struct timeval timeout = { 0, 200000 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

		if (mode >= 4) {
			// Closed while connecting: to the listener that accepts (4), or to
			// the one whose backlog is full (5)
			fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
			connect(fd, (struct sockaddr*)(mode == 4 ? &sAddress : &sFullAddress),
				sizeof(sAddress));
			if (next_random(&seed) % 2 == 0) {
				struct pollfd pollFD = { fd, POLLOUT, 0 };
				poll(&pollFD, 1, next_random(&seed) % 3);
			}
			if (next_random(&seed) % 4 == 0)
				set_linger_reset(fd);
			close_checked(fd);
			__sync_fetch_and_add(&sCounts[mode], 1);
			continue;
		}

		if (connect(fd, (struct sockaddr*)&sAddress, sizeof(sAddress)) != 0) {
			close_checked(fd);
			continue;
		}
		switch (mode) {
			case 0:
				// close at once
				break;
			case 1:
				// reset
				send(fd, buffer, 1, MSG_NOSIGNAL);
				set_linger_reset(fd);
				break;
			case 2:
				// half close, read to the end
				send(fd, buffer, 2000, MSG_NOSIGNAL);
				shutdown(fd, SHUT_WR);
				while (recv(fd, buffer, sizeof(buffer), 0) > 0)
					;
				break;
			case 3:
				// send a lot and close without reading what comes back
				send(fd, buffer, sizeof(buffer), MSG_NOSIGNAL);
				break;
		}
		close_checked(fd);
		__sync_fetch_and_add(&sCounts[mode], 1);
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	int clients = argc > 2 ? atoi(argv[2]) : 16;
	enum { SERVERS = 8, MAX_CLIENTS = 256 };
	if (seconds < 1 || clients < 1 || clients > MAX_CLIENTS) {
		fprintf(stderr, "usage: %s [seconds] [client-threads]\n", argv[0]);
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);

	memset(&sAddress, 0, sizeof(sAddress));
	sAddress.sin_family = AF_INET;
	sAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sFullAddress = sAddress;
	sListener = make_listener(&sAddress, 16);
	sFullListener = make_listener(&sFullAddress, 2);

	pthread_t servers[SERVERS];
	pthread_t threads[MAX_CLIENTS];
	pthread_t relisten;
	for (int i = 0; i < SERVERS; i++)
		pthread_create(&servers[i], NULL, server_thread, (void*)(uintptr_t)i);
	pthread_create(&relisten, NULL, relisten_thread, NULL);
	for (int i = 0; i < clients; i++)
		pthread_create(&threads[i], NULL, client_thread, (void*)(uintptr_t)i);

	for (int i = 0; i < seconds; i++) {
		sleep(1);
		if ((i + 1) % 10 == 0) {
			printf("%d s: %ld accepted\n", i + 1, sAccepted);
			fflush(stdout);
		}
	}
	sQuit = true;

	for (int i = 0; i < clients; i++)
		pthread_join(threads[i], NULL);
	pthread_join(relisten, NULL);
	// The servers wait in accept(): closing the listener ends them
	close_checked(sListener);
	for (int i = 0; i < SERVERS; i++)
		pthread_join(servers[i], NULL);
	close_checked(sFullListener);

	printf("connections: %ld closed at once, %ld reset, %ld half closed, "
		"%ld closed with data coming in, %ld closed while connecting, "
		"%ld to the full backlog; %ld accepted, %ld listeners closed with "
		"connections waiting\n", sCounts[0], sCounts[1], sCounts[2], sCounts[3],
		sCounts[4], sCounts[5], sAccepted, sRelistened);
	printf("%s: %d descriptors could not be closed\n",
		sCloseErrors == 0 ? "PASS" : "FAIL", sCloseErrors);
	return sCloseErrors == 0 ? 0 : 1;
}

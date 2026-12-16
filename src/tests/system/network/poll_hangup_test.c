/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * poll() reports POLLHUP for a stream socket only when neither direction
 * can be used any more. When only the peer has finished sending, the socket
 * is readable (end of stream) and still writable, without POLLHUP. This
 * also holds for an accepted connection.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what, short revents)
{
	printf("%s: %s (revents 0x%x)\n", condition ? "PASS" : "FAIL", what,
		revents);
	if (!condition)
		sFailures++;
}


static short
poll_events(int fd, short events, int timeout)
{
	struct pollfd pollFD = { fd, events, 0 };
	if (poll(&pollFD, 1, timeout) < 0)
		return -1;
	return pollFD.revents;
}


static void
tcp_pair(int* client, int* server)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	bind(listener, (struct sockaddr*)&address, sizeof(address));
	listen(listener, 1);
	getsockname(listener, (struct sockaddr*)&address, &length);
	*client = socket(AF_INET, SOCK_STREAM, 0);
	connect(*client, (struct sockaddr*)&address, sizeof(address));
	*server = accept(listener, NULL, NULL);
	close(listener);
}


static void*
shut_down_later(void* data)
{
	usleep(200000);
	shutdown(*(int*)data, SHUT_WR);
	return NULL;
}


int
main()
{
	int client, server;
	tcp_pair(&client, &server);

	shutdown(client, SHUT_WR);
	usleep(100000);

	short revents = poll_events(server, POLLIN, 1000);
	check((revents & POLLIN) != 0 && (revents & POLLHUP) == 0,
		"peer finished sending: POLLIN, no POLLHUP", revents);
	revents = poll_events(server, POLLOUT, 1000);
	check((revents & POLLOUT) != 0 && (revents & POLLHUP) == 0,
		"peer finished sending: still POLLOUT, no POLLHUP", revents);
	char buffer[4];
	check(read(server, buffer, sizeof(buffer)) == 0,
		"peer finished sending: read() returns 0", 0);

	shutdown(server, SHUT_WR);
	usleep(100000);
	revents = poll_events(server, POLLIN | POLLOUT, 1000);
	check((revents & POLLHUP) != 0 && (revents & POLLIN) != 0,
		"both sides finished sending: POLLHUP and POLLIN", revents);
		// (POLLOUT too, as on Linux: a write() fails at once)
	errno = 0;
	check(read(server, buffer, sizeof(buffer)) == 0,
		"both sides finished sending: read() still returns 0", 0);
	errno = 0;
	check(read(client, buffer, sizeof(buffer)) == 0,
		"both sides finished sending: read() on the other side returns 0", 0);
	close(client);
	close(server);

	// A poll() waiting for nothing but a hang-up is woken up by it.
	tcp_pair(&client, &server);
	shutdown(server, SHUT_WR);
	pthread_t thread;
	pthread_create(&thread, NULL, shut_down_later, &client);
	revents = poll_events(server, 0, 3000);
	check((revents & POLLHUP) != 0,
		"a waiting poll() gets POLLHUP when the peer finishes sending too",
		revents);
	pthread_join(thread, NULL);
	close(client);
	close(server);

	// Unix domain stream sockets: closing one end hangs up the other.
	int pair[2];
	socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
	revents = poll_events(pair[0], POLLIN | POLLOUT, 0);
	check((revents & POLLHUP) == 0, "open socketpair: no POLLHUP", revents);
	close(pair[1]);
	revents = poll_events(pair[0], POLLIN, 1000);
	check((revents & POLLHUP) != 0 && (revents & POLLIN) != 0,
		"closed socketpair peer: POLLIN and POLLHUP", revents);
	close(pair[0]);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

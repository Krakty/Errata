/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A side that shut down its sending direction (FIN_WAIT_2) still receives:
 * when it reads slowly and its receive window fills up, the connection must
 * not be reset. Only a socket that was closed may reset a connection that
 * sends it more.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


static size_t kTotal;
static const size_t kMaxTotal = 4 * 1024 * 1024;
static int sServer;
static int sClient;
static int sEchoError;
static int sWriteError;


static char* sEchoBuffer;
static volatile size_t sEchoReceived;
static volatile int sEchoDone;


/*!	The receiving half of an echo server that, like libuv's, keeps reading
	while its replies are queued: its reading makes room in its receive
	window, and the window updates it sends are pure acknowledgements, also
	while the client's receive window is full.
*/
static void*
echo_read_thread(void* data)
{
	for (;;) {
		ssize_t bytes = recv(sServer, sEchoBuffer + sEchoReceived,
			kTotal - sEchoReceived < 65536 ? kTotal - sEchoReceived : 65536,
			0);
		if (bytes <= 0) {
			if (bytes < 0)
				sEchoError = errno;
			break;
		}
		sEchoReceived += bytes;
		if (sEchoReceived == kTotal)
			break;
	}
	sEchoDone = 1;
	return NULL;
}


static void*
echo_thread(void* data)
{
	size_t sent = 0;
	for (;;) {
		size_t available = sEchoReceived;
		if (sent == available) {
			if (sEchoDone && sent == sEchoReceived)
				break;
			usleep(1000);
			continue;
		}
		ssize_t bytes = send(sServer, sEchoBuffer + sent, available - sent, 0);
		if (bytes < 0) {
			sEchoError = errno;
			return NULL;
		}
		sent += bytes;
	}
	shutdown(sServer, SHUT_WR);
	return NULL;
}


static void*
write_thread(void* data)
{
	static char buffer[65536];
	memset(buffer, 'x', sizeof(buffer));
	for (size_t left = kTotal; left > 0;) {
		ssize_t bytes = send(sClient, buffer,
			left < sizeof(buffer) ? left : sizeof(buffer), 0);
		if (bytes < 0) {
			sWriteError = errno;
			break;
		}
		left -= bytes;
	}
	// half close: the client still receives the echo
	shutdown(sClient, SHUT_WR);
	return NULL;
}


static int
run_once(size_t total)
{
	kTotal = total;
	sEchoReceived = 0;
	sEchoDone = 0;
	sEchoError = 0;
	sWriteError = 0;

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	bind(listener, (struct sockaddr*)&address, sizeof(address));
	listen(listener, 1);
	getsockname(listener, (struct sockaddr*)&address, &length);

	sClient = socket(AF_INET, SOCK_STREAM, 0);
	connect(sClient, (struct sockaddr*)&address, sizeof(address));
	sServer = accept(listener, NULL, NULL);
	close(listener);

	pthread_t echoReadThread, echoThread, writeThread;
	pthread_create(&echoReadThread, NULL, echo_read_thread, NULL);
	pthread_create(&echoThread, NULL, echo_thread, NULL);
	pthread_create(&writeThread, NULL, write_thread, NULL);

	// Read only once all is written and the client half closed: its
	// receive window is full by then, while the echo server still sends
	// acknowledgements (of the FIN, and window updates).
	pthread_join(writeThread, NULL);
	usleep(20000);

	static char buffer[65536];
	size_t received = 0;
	int readError = 0;
	for (;;) {
		ssize_t bytes = recv(sClient, buffer, sizeof(buffer), 0);
		if (bytes < 0) {
			readError = errno;
			break;
		}
		if (bytes == 0)
			break;
		received += bytes;
	}
	pthread_join(echoReadThread, NULL);
	pthread_join(echoThread, NULL);
	close(sClient);
	close(sServer);

	if (readError == 0 && sWriteError == 0 && sEchoError == 0
		&& received == kTotal) {
		return 0;
	}
	printf("FAIL: %zu bytes: got %zu, read: %s, write: %s, echo: %s\n",
		kTotal, received, readError != 0 ? strerror(readError) : "ok",
		sWriteError != 0 ? strerror(sWriteError) : "ok",
		sEchoError != 0 ? strerror(sEchoError) : "ok");
	return 1;
}


int
main(int argc, char** argv)
{
	signal(SIGPIPE, SIG_IGN);
	sEchoBuffer = (char*)malloc(kMaxTotal);

	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	int failures = 0;
	for (int i = 0; i < rounds; i++)
		failures += run_once(kMaxTotal - (size_t)i * 4099);

	printf("%s: a half closed client gets all of its echo, %d of %d "
		"rounds failed\n", failures == 0 ? "PASS" : "FAIL", failures,
		rounds);
	return failures == 0 ? 0 : 1;
}

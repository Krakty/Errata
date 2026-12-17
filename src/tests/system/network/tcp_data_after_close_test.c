/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Data sent to a TCP connection the peer has closed (not only shut down) is
 * answered with a reset, so the sender's write()s fail soon (EPIPE or
 * ECONNRESET), as on other systems, instead of filling the window.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <OS.h>


int
main()
{
	signal(SIGPIPE, SIG_IGN);

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	bind(listener, (struct sockaddr*)&address, sizeof(address));
	listen(listener, 1);
	getsockname(listener, (struct sockaddr*)&address, &length);

	int client = socket(AF_INET, SOCK_STREAM, 0);
	connect(client, (struct sockaddr*)&address, sizeof(address));
	int server = accept(listener, NULL, NULL);
	close(listener);

	close(server);
	usleep(100000);

	// Write until a write fails, for at most a second.
	bigtime_t start = system_time();
	int writes = 0;
	ssize_t result = 0;
	while (system_time() - start < 1000000) {
		result = send(client, "data", 4, MSG_DONTWAIT);
		if (result < 0 && errno != EWOULDBLOCK)
			break;
		writes++;
		usleep(1000);
	}
	int error = errno;
	close(client);

	int ok = result < 0 && (error == EPIPE || error == ECONNRESET);
	printf("%s: writing to a closed peer fails after %d write(s) "
		"(%s)\n", ok ? "PASS" : "FAIL", writes,
		result < 0 ? strerror(error) : "no error within 1 s");
	return ok ? 0 : 1;
}

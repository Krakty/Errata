/*
 * SPDX-License-Identifier: MIT
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>


static int
test_limit(int senderIsServer)
{
	struct sockaddr_in address = { 0 };
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	int client = socket(AF_INET, SOCK_STREAM, 0);
	int limit = 8192;
	if (listener < 0 || client < 0
		|| setsockopt(listener, SOL_SOCKET, senderIsServer ? SO_SNDBUF : SO_RCVBUF,
			&limit, sizeof(limit)) != 0
		|| setsockopt(client, SOL_SOCKET, senderIsServer ? SO_RCVBUF : SO_SNDBUF,
			&limit, sizeof(limit)) != 0
		|| bind(listener, (struct sockaddr*)&address, length) != 0
		|| listen(listener, 1) != 0
		|| getsockname(listener, (struct sockaddr*)&address, &length) != 0
		|| connect(client, (struct sockaddr*)&address, length) != 0)
		return 1;
	int server = accept(listener, NULL, NULL);
	if (server < 0)
		return 1;
	close(listener);

	// Nobody drains the receiver. After the peer acknowledges its first
	// window, no more than one send queue and one receive queue fit.
	int sender = senderIsServer ? server : client;
	static char bytes[65536];
	ssize_t total = 0;
	for (int i = 0; i < 8; i++) {
		ssize_t written = send(sender, bytes, sizeof(bytes), MSG_DONTWAIT);
		if (written > 0)
			total += written;
		else if (written == 0 || errno != EWOULDBLOCK)
			return 1;
		usleep(10000);
	}
	close(server);
	close(client);
	printf("inherited %s: queued %zd, combined limit %d\n",
		senderIsServer ? "SO_SNDBUF" : "SO_RCVBUF", total, 2 * limit);
	return total <= 0 || total > 2 * limit;
}


int
main(void)
{
	int failures = test_limit(1);
	failures += test_limit(0);
	return failures == 0 ? 0 : 1;
}

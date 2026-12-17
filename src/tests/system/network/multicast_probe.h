/*
 * SPDX-License-Identifier: MIT
 */


#ifndef MULTICAST_PROBE_H
#define MULTICAST_PROBE_H


#include <OS.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


// Other hosts running the same test can join the same group and pick
// the same port. Only our own datagram tests local delivery.
static int
multicast_probe(int receiver, int sender, const struct sockaddr* group,
	socklen_t length, int timeout, struct msghdr* control)
{
	uint64 probe;
	if (getentropy(&probe, sizeof(probe)) != 0) {
		perror("getentropy");
		exit(1);
	}
	if (sendto(sender, &probe, sizeof(probe), 0, group, length)
			!= sizeof(probe)) {
		printf("note: sendto(): %s\n", strerror(errno));
		return -1;
	}

	bigtime_t deadline = system_time() + timeout * 1000;
	struct pollfd pollFD = { receiver, POLLIN, 0 };
	while (timeout > 0) {
		int ready = poll(&pollFD, 1, timeout);
		if (ready == 0)
			return 0;
		if (ready < 0) {
			perror("poll");
			exit(1);
		}

		uint64 value;
		struct iovec vector = { &value, sizeof(value) };
		struct msghdr message = { 0 };
		if (control != NULL)
			message = *control;
		message.msg_iov = &vector;
		message.msg_iovlen = 1;
		ssize_t bytes = recvmsg(receiver, &message, 0);
		if (bytes < 0) {
			perror("recvmsg");
			exit(1);
		}
		if (bytes == sizeof(value) && (message.msg_flags & MSG_TRUNC) == 0
			&& value == probe) {
			if (control != NULL)
				control->msg_controllen = message.msg_controllen;
			return 1;
		}
		timeout = (deadline - system_time() + 999) / 1000;
	}
	return 0;
}


#endif	// MULTICAST_PROBE_H

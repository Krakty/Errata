/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Many threads write to, and many threads read from, the same AF_UNIX
	socket, so that both the reader and the writer queue of the socket's
	fifo have many waiters. Every byte written must be read exactly once,
	and nobody may be left waiting: a missed wakeup shows up as a hang.

	For SOCK_STREAM the writing end is shut down at the end, and every
	queued reader must see end of file. Only the first one used to: the
	others waited forever to become the first in the queue.

	Runs for SOCK_STREAM and SOCK_DGRAM, with small and large buffers.
	An optional argument sets the number of messages per writer.
*/


#include <errno.h>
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


#define WRITERS			12
#define READERS			12
#define MESSAGES		1000

static int sMessages = MESSAGES;
#define MESSAGE_SIZE	64


struct test {
	int			type;
	int			fds[2];
	int64_t		messages_left;
	pthread_mutex_t lock;
	uint64_t	sum_written;
	uint64_t	sum_read;
	int64_t		bytes_read;
};


static uint64_t
fill(unsigned char* buffer, int writer, int index)
{
	uint64_t sum = 0;
	for (int i = 0; i < MESSAGE_SIZE; i++) {
		buffer[i] = (unsigned char)(writer * 31 + index * 7 + i);
		sum += buffer[i];
	}
	return sum;
}


static void*
writer_thread(void* data)
{
	struct test* test = data;
	static int sNextWriter;
	int writer = __sync_fetch_and_add(&sNextWriter, 1);
	uint64_t sum = 0;

	for (int i = 0; i < sMessages; i++) {
		unsigned char buffer[MESSAGE_SIZE];
		sum += fill(buffer, writer, i);

		size_t done = 0;
		while (done < sizeof(buffer)) {
			ssize_t written = write(test->fds[0], buffer + done,
				sizeof(buffer) - done);
			if (written < 0) {
				if (errno == EINTR)
					continue;
				fprintf(stderr, "write: %s\n", strerror(errno));
				exit(1);
			}
			done += written;
		}
	}

	pthread_mutex_lock(&test->lock);
	test->sum_written += sum;
	pthread_mutex_unlock(&test->lock);
	return NULL;
}


static void*
reader_thread(void* data)
{
	struct test* test = data;
	uint64_t sum = 0;
	int64_t bytes = 0;

	while (true) {
		unsigned char buffer[MESSAGE_SIZE * 3];
		ssize_t bytesRead = read(test->fds[1], buffer,
			test->type == SOCK_DGRAM ? sizeof(buffer) : 1 + rand() % 150);
		if (bytesRead < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "read: %s\n", strerror(errno));
			exit(1);
		}
		if (bytesRead == 0)
			break;
		if (test->type == SOCK_DGRAM && bytesRead != MESSAGE_SIZE) {
			fprintf(stderr, "datagram of %zd bytes, expected %d\n",
				bytesRead, MESSAGE_SIZE);
			exit(1);
		}
		for (ssize_t i = 0; i < bytesRead; i++)
			sum += buffer[i];
		bytes += bytesRead;

		if (test->type == SOCK_DGRAM
			&& __sync_sub_and_fetch(&test->messages_left, 1) < 0) {
			break;
		}
	}

	pthread_mutex_lock(&test->lock);
	test->sum_read += sum;
	test->bytes_read += bytes;
	pthread_mutex_unlock(&test->lock);
	return NULL;
}


static int
run(int type, int bufferSize)
{
	struct test test;
	memset(&test, 0, sizeof(test));
	test.type = type;
	test.messages_left = (int64_t)WRITERS * sMessages;
	pthread_mutex_init(&test.lock, NULL);

	if (socketpair(AF_UNIX, type, 0, test.fds) != 0) {
		perror("socketpair");
		return 1;
	}
	if (bufferSize > 0) {
		setsockopt(test.fds[0], SOL_SOCKET, SO_SNDBUF, &bufferSize,
			sizeof(bufferSize));
		setsockopt(test.fds[1], SOL_SOCKET, SO_RCVBUF, &bufferSize,
			sizeof(bufferSize));
	}

	struct timespec start, end;
	clock_gettime(CLOCK_MONOTONIC, &start);

	pthread_t writers[WRITERS], readers[READERS];
	for (int i = 0; i < READERS; i++)
		pthread_create(&readers[i], NULL, reader_thread, &test);
	for (int i = 0; i < WRITERS; i++)
		pthread_create(&writers[i], NULL, writer_thread, &test);

	for (int i = 0; i < WRITERS; i++)
		pthread_join(writers[i], NULL);

	if (type == SOCK_STREAM) {
		// The readers see end of file once everything has been read.
		shutdown(test.fds[0], SHUT_WR);
	} else {
		// Datagram sockets have no end of file: one empty-handed message
		// count per reader lets each of them leave once all is read.
		unsigned char buffer[MESSAGE_SIZE] = { 0 };
		for (int i = 0; i < READERS; i++)
			write(test.fds[0], buffer, sizeof(buffer));
	}

	for (int i = 0; i < READERS; i++)
		pthread_join(readers[i], NULL);

	clock_gettime(CLOCK_MONOTONIC, &end);
	double elapsed = (end.tv_sec - start.tv_sec)
		+ (end.tv_nsec - start.tv_nsec) / 1e9;

	int64_t expected = (int64_t)WRITERS * sMessages * MESSAGE_SIZE;
	int64_t bytesRead = test.bytes_read;
	if (type == SOCK_DGRAM) {
		// the terminating zero messages were read as well
		bytesRead -= (int64_t)READERS * MESSAGE_SIZE;
	}

	const char* name = type == SOCK_STREAM ? "stream" : "dgram";
	if (bytesRead != expected || test.sum_read != test.sum_written) {
		fprintf(stderr, "%s, buffer %d: read %lld of %lld bytes, sum %llu of "
			"%llu\n", name, bufferSize, (long long)bytesRead,
			(long long)expected, (unsigned long long)test.sum_read,
			(unsigned long long)test.sum_written);
		return 1;
	}

	printf("%s, buffer %d: ok, %.3f s\n", name, bufferSize, elapsed);
	close(test.fds[0]);
	close(test.fds[1]);
	return 0;
}


int
main(int argc, char** argv)
{
	// messages per writer, for timing
	if (argc > 1)
		sMessages = atoi(argv[1]);

	// A missed wakeup leaves threads waiting forever.
	alarm(120);

	int failed = 0;
	failed |= run(SOCK_STREAM, 0);
	failed |= run(SOCK_STREAM, 1024);
	failed |= run(SOCK_DGRAM, 0);
	failed |= run(SOCK_DGRAM, 1024);
	return failed;
}

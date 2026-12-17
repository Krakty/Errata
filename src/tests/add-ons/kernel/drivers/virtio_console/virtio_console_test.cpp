/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Tests the virtio console driver against a port whose host side echoes what
 * it receives (a QEMU socket chardev with an echoing program on the host):
 *
 *	virtio_console_test echo <name>
 *		exclusive open, poll and non-blocking reads, and 4 MiB in writes of
 *		many sizes coming back intact
 *	virtio_console_test wait-add <name> <seconds>
 *		waits for a hot-plugged port to appear
 *	virtio_console_test wait-remove <name> <seconds>
 *		blocks in read() and poll() while the port is unplugged: both have
 *		to return (end of file), and the device has to go away
 *	virtio_console_test wait-remove-late <name> <seconds> <busy seconds>
 *		as wait-remove, but the poll() runs at the lowest priority while
 *		threads above normal priority keep all CPUs busy for <busy seconds>:
 *		the port is unpublished and the descriptor disconnected before
 *		poll() gets to deselect, which used to leave its select info behind
 *		for close() to use after it was gone (a kernel panic)
 */


#include <algorithm>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <OS.h>


static int sFailures = 0;


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: ", ok ? "PASS" : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	if (!ok)
		sFailures++;
}


static void
port_path(const char* name, char* path, size_t size)
{
	snprintf(path, size, "/dev/ports/virtio/%s", name);
}


static bool
read_exactly(int fd, uint8* buffer, size_t length, int timeoutMs)
{
	size_t done = 0;
	while (done < length) {
		struct pollfd pfd = { fd, POLLIN, 0 };
		int result = poll(&pfd, 1, timeoutMs);
		if (result <= 0)
			return false;
		ssize_t bytesRead = read(fd, buffer + done, length - done);
		if (bytesRead < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (bytesRead <= 0)
			return false;
		done += bytesRead;
	}
	return true;
}


static bool
write_all(int fd, const uint8* buffer, size_t length)
{
	size_t done = 0;
	while (done < length) {
		ssize_t written = write(fd, buffer + done, length - done);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		done += written;
	}
	return true;
}


static int
test_echo(const char* name)
{
	char path[256];
	port_path(name, path, sizeof(path));

	int fd = open(path, O_RDWR);
	check(fd >= 0, "open %s (%s)", path, fd < 0 ? strerror(errno) : "ok");
	if (fd < 0)
		return 1;

	int second = open(path, O_RDWR);
	check(second < 0 && errno == B_BUSY, "a second open is refused (%s)",
		second < 0 ? strerror(errno) : "it was not");
	if (second >= 0)
		close(second);

	// let the host side see the open and settle
	snooze(300000);

	// Nothing to read yet: poll times out, a non-blocking read says so.
	struct pollfd pfd = { fd, POLLIN, 0 };
	int result = poll(&pfd, 1, 200);
	check(result == 0, "poll() without data times out (%d)", result);

	pfd.events = POLLOUT;
	result = poll(&pfd, 1, 200);
	check(result == 1 && (pfd.revents & POLLOUT) != 0,
		"poll() says writable (%d, %#x)", result, pfd.revents);

	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	uint8 byte;
	ssize_t bytesRead = read(fd, &byte, 1);
	check(bytesRead < 0 && (errno == EAGAIN || errno == B_WOULD_BLOCK),
		"non-blocking read without data (%zd, %s)", bytesRead,
		strerror(errno));
	fcntl(fd, F_SETFL, flags);

	// A small message, then one that poll() has to report.
	const char hello[] = "hello, host";
	bool ok = write_all(fd, (const uint8*)hello, sizeof(hello));
	char reply[sizeof(hello)];
	ok = ok && read_exactly(fd, (uint8*)reply, sizeof(reply), 5000);
	check(ok && memcmp(reply, hello, sizeof(hello)) == 0,
		"small message echoed");

	// 4 MiB in writes of varying sizes, read back concurrently
	const size_t kTotal = 4 * 1024 * 1024;
	uint8* out = (uint8*)malloc(kTotal);
	uint8* in = (uint8*)malloc(kTotal);
	uint32 seed = 12345;
	for (size_t i = 0; i < kTotal; i++) {
		seed = seed * 1103515245 + 12345;
		out[i] = seed >> 16;
	}

	// Write without blocking: a blocking write() of more than the port's
	// transmit buffers waits for the host to take them, while the host's
	// echo waits for this side to read -- each would wait for the other.
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	bigtime_t start = system_time();
	size_t written = 0;
	size_t received = 0;
	size_t step = 1;
	ok = true;
	while (ok && received < kTotal) {
		struct pollfd pfds = { fd, POLLIN, 0 };
		if (written < kTotal)
			pfds.events |= POLLOUT;
		if (poll(&pfds, 1, 5000) <= 0) {
			ok = false;
			break;
		}
		if ((pfds.revents & POLLIN) != 0) {
			ssize_t count = read(fd, in + received, kTotal - received);
			if (count > 0)
				received += count;
			else if (count == 0
				|| (errno != EAGAIN && errno != B_WOULD_BLOCK))
				ok = false;
		}
		if ((pfds.revents & POLLOUT) != 0 && written < kTotal) {
			size_t chunk = std::min(step, kTotal - written);
			ssize_t count = write(fd, out + written, chunk);
			if (count > 0)
				written += count;
			else if (count == 0
				|| (errno != EAGAIN && errno != B_WOULD_BLOCK))
				ok = false;
			step = step * 2 + 1;
			if (step > 100000)
				step = 1;
		}
	}
	bigtime_t elapsed = system_time() - start;
	fcntl(fd, F_SETFL, flags);
	check(ok && received == kTotal && memcmp(in, out, kTotal) == 0,
		"4 MiB echoed intact (%zu bytes back, %.1f MiB/s)", received,
		received / 1048576.0 / (elapsed / 1000000.0));
	free(out);
	free(in);

	close(fd);

	// a new open works after the close
	fd = open(path, O_RDWR);
	check(fd >= 0, "open again after close");
	if (fd >= 0)
		close(fd);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}


static int
test_wait_add(const char* name, int seconds)
{
	char path[256];
	port_path(name, path, sizeof(path));
	bigtime_t deadline = system_time() + seconds * 1000000LL;
	struct stat st;
	while (stat(path, &st) != 0) {
		if (system_time() > deadline) {
			check(false, "%s appeared", path);
			return 1;
		}
		snooze(100000);
	}
	int fd = open(path, O_RDWR);
	check(fd >= 0, "%s appeared and opens", path);
	if (fd >= 0)
		close(fd);
	return sFailures == 0 ? 0 : 1;
}


static int
test_wait_remove(const char* name, int seconds)
{
	char path[256];
	port_path(name, path, sizeof(path));
	int fd = open(path, O_RDWR);
	check(fd >= 0, "open %s", path);
	if (fd < 0)
		return 1;
	printf("READY\n");
	fflush(stdout);

	struct pollfd pfd = { fd, POLLIN, 0 };
	int result = poll(&pfd, 1, seconds * 1000);
	check(result == 1, "poll() returns when the port goes (%d, %#x)", result,
		pfd.revents);

	uint8 buffer[64];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	check(bytesRead == 0, "read() returns end of file (%zd)", bytesRead);

	ssize_t written = write(fd, "x", 1);
	check(written < 0, "write() fails (%s)", strerror(errno));
	close(fd);

	struct stat st;
	check(stat(path, &st) != 0, "%s is gone", path);
	return sFailures == 0 ? 0 : 1;
}


struct LatePoll {
	int			fd;
	int			timeoutMs;
	int			result;
	short		revents;
};


static volatile bool sBusy;


static status_t
busy_thread(void*)
{
	while (sBusy)
		;
	return B_OK;
}


static status_t
late_poll_thread(void* data)
{
	LatePoll* late = (LatePoll*)data;
	struct pollfd pfd = { late->fd, POLLIN, 0 };
	late->result = poll(&pfd, 1, late->timeoutMs);
	late->revents = pfd.revents;
	return B_OK;
}


static int
test_wait_remove_late(const char* name, int seconds, int busySeconds)
{
	char path[256];
	port_path(name, path, sizeof(path));
	int fd = open(path, O_RDWR);
	check(fd >= 0, "open %s", path);
	if (fd < 0)
		return 1;

	LatePoll late = { fd, seconds * 1000, -2, 0 };
	thread_id poller = spawn_thread(late_poll_thread, "late poll",
		B_LOWEST_ACTIVE_PRIORITY, &late);
	resume_thread(poller);
	snooze(200000);
		// let it get into poll()

	// READY comes before the busy threads, which keep sshd from running too;
	// the port is to be unplugged in the busy time that starts 2 s later
	printf("READY\n");
	fflush(stdout);
	snooze(2000000);

	system_info info;
	get_system_info(&info);
	int32 busyCount = std::min((int32)info.cpu_count * 2, (int32)64);
	thread_id busy[64];
	sBusy = true;
	for (int32 i = 0; i < busyCount; i++) {
		busy[i] = spawn_thread(busy_thread, "busy", B_URGENT_DISPLAY_PRIORITY,
			NULL);
		resume_thread(busy[i]);
	}

	snooze(busySeconds * 1000000LL);
	sBusy = false;
	for (int32 i = 0; i < busyCount; i++) {
		status_t status;
		wait_for_thread(busy[i], &status);
	}
	status_t status;
	wait_for_thread(poller, &status);
	check(late.result == 1, "late poll() returns when the port goes (%d, %#x)",
		late.result, late.revents);

	// the port is gone: the descriptor is disconnected and this close() is
	// the one that used to find the poll's select info still registered
	uint8 buffer[64];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	check(bytesRead <= 0, "read() after the port went (%zd)", bytesRead);
	check(close(fd) == 0, "close() after the port went");

	struct stat st;
	check(stat(path, &st) != 0, "%s is gone", path);
	return sFailures == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc >= 3 && strcmp(argv[1], "echo") == 0)
		return test_echo(argv[2]);
	if (argc >= 4 && strcmp(argv[1], "wait-add") == 0)
		return test_wait_add(argv[2], atoi(argv[3]));
	if (argc >= 4 && strcmp(argv[1], "wait-remove") == 0)
		return test_wait_remove(argv[2], atoi(argv[3]));
	if (argc >= 5 && strcmp(argv[1], "wait-remove-late") == 0)
		return test_wait_remove_late(argv[2], atoi(argv[3]), atoi(argv[4]));

	fprintf(stderr, "usage: %s echo <name>\n"
		"       %s wait-add <name> <seconds>\n"
		"       %s wait-remove <name> <seconds>\n"
		"       %s wait-remove-late <name> <seconds> <busy seconds>\n",
		argv[0], argv[0], argv[0], argv[0]);
	return 2;
}

/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Event queues (the kernel object behind kqueue()) and the descriptors
	they watch, at the points where a descriptor leaves its slot other than
	through close(): exec with close-on-exec set, and the exit of the team.

	An event queue leaves its select infos in the slots of the descriptors it
	watches for as long as the registration exists, and each info holds a
	reference to the descriptor. Exec and team exit emptied the slots without
	deselecting the infos. After an exec the next descriptor that got such a
	slot lost a reference it never had when it was closed, and was freed
	while still in use; after an exit the watched descriptors were never
	freed, and their volume could not be unmounted.

	Usage: event_queue_test [exec|exit|close|all]
	The "exit" case mounts a ramfs on a directory in /tmp.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <fs_volume.h>

#include <event_queue_defs.h>
#include <syscalls.h>


static int sFailures = 0;


#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			printf("FAIL (line %d): ", __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
			sFailures++; \
		} \
	} while (false)


static status_t
queue_select(int queue, int fd, int32 events)
{
	event_wait_info info = {};
	info.object = fd;
	info.type = B_OBJECT_TYPE_FD;
	info.events = events;
	status_t status = _kern_event_queue_select(queue, &info, 1);
	if (status != B_OK && info.events < 0)
		return info.events;
	return status;
}


/*!	Takes all pending events off the queue without waiting, and returns those
	reported for \a fd (and for \a otherFD in \a _otherEvents): 0 if there
	are none, or an error.
*/
static int32
queue_events(int queue, int fd, int otherFD = -1, int32* _otherEvents = NULL)
{
	int32 events = 0;
	if (_otherEvents != NULL)
		*_otherEvents = 0;

	while (true) {
		event_wait_info infos[8];
		ssize_t count = _kern_event_queue_wait(queue, infos, 8,
			B_RELATIVE_TIMEOUT, 0);
		if (count == B_WOULD_BLOCK || count == B_TIMED_OUT || count == 0)
			return events;
		if (count < 0)
			return count;
		for (ssize_t i = 0; i < count; i++) {
			if (infos[i].type != B_OBJECT_TYPE_FD)
				continue;
			if (infos[i].object == fd)
				events |= infos[i].events;
			else if (infos[i].object == otherFD && _otherEvents != NULL)
				*_otherEvents |= infos[i].events;
		}
	}
}


// #pragma mark - exec


static const int kExecRounds = 200;


static int
after_exec(int queue, int watchedPipe, int watchedFile, int reader)
{
	// both were closed by the exec
	CHECK(fcntl(watchedPipe, F_GETFD) == -1 && errno == EBADF,
		"fd %d survived the exec", watchedPipe);
	CHECK(fcntl(watchedFile, F_GETFD) == -1 && errno == EBADF,
		"fd %d survived the exec", watchedFile);

	// ... and the queue has been told so
	int32 fileEvents;
	int32 events = queue_events(queue, watchedPipe, watchedFile, &fileEvents);
	CHECK(events > 0 && (events & B_EVENT_INVALID) != 0,
		"no B_EVENT_INVALID for the pipe closed by exec: %#" B_PRIx32, events);
	CHECK(fileEvents > 0 && (fileEvents & B_EVENT_INVALID) != 0,
		"no B_EVENT_INVALID for the file closed by exec: %#" B_PRIx32,
		fileEvents);
	CHECK(queue_select(queue, watchedPipe, -1) == B_ENTRY_NOT_FOUND,
		"the pipe closed by exec is still registered");
	CHECK(queue_select(queue, watchedFile, -1) == B_ENTRY_NOT_FOUND,
		"the file closed by exec is still registered");

	// the write end is closed for good: the reader gets the end of the file
	char buffer[4];
	fcntl(reader, F_SETFL, O_NONBLOCK);
	ssize_t bytesRead = read(reader, buffer, sizeof(buffer));
	CHECK(bytesRead == 0, "reading from the pipe: %zd (%s), expected EOF",
		bytesRead, bytesRead < 0 ? strerror(errno) : "data");

	// New descriptors in the two slots. Each is referred to by a second slot
	// as well; when the first is closed, the stale infos took references
	// away that belong to the second, which then used a freed descriptor.
	for (int round = 0; round < kExecRounds; round++) {
		int fds[2];
		int copies[2];
		for (int i = 0; i < 2; i++) {
			fds[i] = open("/boot/system/lib/libroot.so", O_RDONLY);
			if (fds[i] < 0) {
				CHECK(false, "open: %s", strerror(errno));
				return 1;
			}
		}
		if (round == 0) {
			CHECK(fds[0] == watchedPipe && fds[1] == watchedFile,
				"new descriptors are %d and %d, not in the watched slots %d"
				" and %d", fds[0], fds[1], watchedPipe, watchedFile);
		}
		for (int i = 0; i < 2; i++)
			copies[i] = fcntl(fds[i], F_DUPFD, 100);
		for (int i = 0; i < 2; i++)
			close(fds[i]);
		for (int i = 0; i < 2; i++) {
			char data[4] = {};
			struct stat st;
			CHECK(fstat(copies[i], &st) == 0 && st.st_size > 0,
				"fstat() of the second slot: %s", strerror(errno));
			CHECK(pread(copies[i], data, 4, 0) == 4
				&& memcmp(data, "\177ELF", 4) == 0,
				"reading through the second slot");
			close(copies[i]);
		}
	}

	// the slots can be watched again
	int fds[2];
	if (pipe(fds) != 0)
		return 1;
	CHECK(fds[0] == watchedPipe, "pipe in slot %d, not %d", fds[0],
		watchedPipe);
	CHECK(queue_select(queue, fds[0], B_EVENT_READ) == B_OK,
		"registering the new pipe");
	CHECK(queue_events(queue, fds[0]) == 0, "event for an empty pipe");
	CHECK(write(fds[1], "x", 1) == 1, "write");
	events = queue_events(queue, fds[0]);
	CHECK(events > 0 && (events & B_EVENT_READ) != 0,
		"no read event for the new pipe: %#" B_PRIx32, events);
	close(fds[0]);
	close(fds[1]);
	close(queue);

	printf("exec: %s\n", sFailures == 0 ? "ok" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}


static int
test_exec(const char* program)
{
	int queue = _kern_event_queue_create(0);
	if (queue < 0) {
		printf("event_queue_create: %s\n", strerror(queue));
		return 1;
	}

	int fds[2];
	if (pipe(fds) != 0)
		return 1;
	int file = open("/boot/system/lib/libroot.so", O_RDONLY | O_CLOEXEC);
	if (file < 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0)
		return 1;

	CHECK(queue_select(queue, fds[1], B_EVENT_WRITE) == B_OK,
		"registering the pipe");
	CHECK(queue_select(queue, file, B_EVENT_READ) == B_OK,
		"registering the file");
	// take the events reported at once off the queue
	queue_events(queue, -1);

	char arguments[4][16];
	snprintf(arguments[0], 16, "%d", queue);
	snprintf(arguments[1], 16, "%d", fds[1]);
	snprintf(arguments[2], 16, "%d", file);
	snprintf(arguments[3], 16, "%d", fds[0]);
	fflush(stdout);
	execl(program, program, "after-exec", arguments[0], arguments[1],
		arguments[2], arguments[3], (char*)NULL);
	printf("exec %s: %s\n", program, strerror(errno));
	return 1;
}


// #pragma mark - exit


static const int kExitChildren = 100;


static int
test_exit()
{
	char mountPoint[64];
	snprintf(mountPoint, sizeof(mountPoint), "/tmp/event_queue_test.%d",
		(int)getpid());
	if (mkdir(mountPoint, 0755) != 0)
		return 1;
	dev_t volume = fs_mount_volume(mountPoint, NULL, "ramfs", 0, NULL);
	if (volume < 0) {
		printf("mounting a ramfs: %s\n", strerror(volume));
		rmdir(mountPoint);
		return 1;
	}

	char path[128];
	snprintf(path, sizeof(path), "%s/file", mountPoint);

	int badChildren = 0;
	for (int i = 0; i < kExitChildren; i++) {
		pid_t child = fork();
		if (child == 0) {
			// exit with a queue that watches a file on the volume and a pipe
			int queue = _kern_event_queue_create(0);
			int file = open(path, O_RDWR | O_CREAT, 0644);
			int fds[2];
			if (queue < 0 || file < 0 || pipe(fds) != 0)
				_exit(2);
			if (queue_select(queue, file, B_EVENT_READ) != B_OK
				|| queue_select(queue, fds[0], B_EVENT_READ) != B_OK) {
				_exit(3);
			}
			// one watched descriptor above the queue's slot, one below
			int low = open(path, O_RDONLY);
			if (dup2(low, 0) != 0 || queue_select(queue, 0, B_EVENT_READ)
					!= B_OK) {
				_exit(4);
			}
			_exit(0);
		}
		int status;
		if (child < 0 || waitpid(child, &status, 0) != child
			|| !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			badChildren++;
		}
	}
	CHECK(badChildren == 0, "%d of %d children failed", badChildren,
		kExitChildren);

	unlink(path);
	status_t status = fs_unmount_volume(mountPoint, 0);
	CHECK(status == B_OK, "unmounting the volume the children watched files"
		" on: %s", strerror(status));
	// Not forced when that fails: descriptors that are in no I/O context
	// cannot be disconnected, and the unmount would wait for them forever.
	rmdir(mountPoint);

	printf("exit: %s\n", sFailures == 0 ? "ok" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}


// #pragma mark - close, dup2


static int
test_close()
{
	int queue = _kern_event_queue_create(O_CLOEXEC);
	if (queue < 0)
		return 1;

	for (int round = 0; round < 100; round++) {
		int fds[2];
		int other[2];
		if (pipe(fds) != 0 || pipe(other) != 0)
			return 1;

		// close() of a watched descriptor
		CHECK(queue_select(queue, fds[0], B_EVENT_READ) == B_OK, "select");
		close(fds[0]);
		int32 events = queue_events(queue, fds[0]);
		CHECK(events > 0 && (events & B_EVENT_INVALID) != 0,
			"no B_EVENT_INVALID after close(): %#" B_PRIx32, events);

		// dup2() onto a watched descriptor
		CHECK(queue_select(queue, fds[1], B_EVENT_WRITE) == B_OK, "select");
		queue_events(queue, -1);
		CHECK(dup2(other[0], fds[1]) == fds[1], "dup2");
		events = queue_events(queue, fds[1]);
		CHECK(events > 0 && (events & B_EVENT_INVALID) != 0,
			"no B_EVENT_INVALID after dup2(): %#" B_PRIx32, events);

		// the slot holds the read end of the other pipe now, watch that
		CHECK(queue_select(queue, fds[1], B_EVENT_READ) == B_OK, "select");
		CHECK(queue_events(queue, fds[1]) == 0, "event for an empty pipe");
		CHECK(write(other[1], "x", 1) == 1, "write");
		events = queue_events(queue, fds[1]);
		CHECK(events > 0 && (events & B_EVENT_READ) != 0,
			"no read event after dup2(): %#" B_PRIx32, events);

		// removing the registration and closing afterwards
		CHECK(queue_select(queue, fds[1], 0) == B_OK, "deselect");
		close(fds[1]);
		CHECK(queue_events(queue, fds[1]) == 0,
			"event for a descriptor that is not registered");

		// the queue is closed before a descriptor it watches
		int second = _kern_event_queue_create(0);
		CHECK(second >= 0 && queue_select(second, other[0], B_EVENT_READ)
			== B_OK, "second queue");
		close(second);
		char c;
		CHECK(read(other[0], &c, 1) == 1, "read");
		close(other[0]);
		close(other[1]);
	}
	close(queue);

	printf("close: %s\n", sFailures == 0 ? "ok" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	const char* test = argc > 1 ? argv[1] : "all";

	if (strcmp(test, "after-exec") == 0 && argc == 6) {
		return after_exec(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
			atoi(argv[5]));
	}

	const bool all = strcmp(test, "all") == 0;
	int result = 0;
	if (all || strcmp(test, "close") == 0)
		result |= test_close();
	if (all || strcmp(test, "exit") == 0)
		result |= test_exit();
	if (all || strcmp(test, "exec") == 0) {
		// does not return when the exec works
		result |= test_exec(argv[0]);
	}
	return result;
}

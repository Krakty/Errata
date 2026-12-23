/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * forced_unmount_fd_race_test: a volume is unmounted by force while threads
 * and processes use, duplicate and close descriptors of its files.
 *
 * A forced unmount disconnects the descriptors of the volume, and put_fd()
 * closes and frees the object behind a disconnected descriptor as soon as
 * only the descriptor table slots still refer to it. put_fd() decided that
 * after it had given up its own reference, and neither it nor close() made
 * sure the object was closed only once: two of them could close and free the
 * same file at the same time, and the file system's free_cookie() hook ran
 * twice on one cookie, or on one that the other was still using (RenkuOS
 * issue #1552: a page fault in bfs_free_cookie() called from close()).
 *
 * In every round the test mounts the volume, opens files on it, and lets
 *  - threads write to a file,
 *  - threads dup() and close() its descriptor,
 *  - threads open a file, dup2() it over a slot and close the first
 *    descriptor, as dd does with its output,
 *  - threads wait in poll() on it,
 *  - child processes do the same with the descriptors they inherited,
 * then unmounts the volume by force and closes everything. The kernel must
 * not panic, the unmount must succeed, every close() must return 0, and the
 * volume must mount again and be clean (checked by the caller with checkfs).
 *
 * usage: forced_unmount_fd_race_test <device> <mount point> [rounds
 *            [milliseconds before the unmount]]
 *   The device must have a BFS volume on it, which the test writes to.
 * Exit status: 0 passed, 1 failed, 2 the test could not be run.
 */


#include <OS.h>
#include <fs_volume.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


#define WRITERS		2
#define DUPPERS		3
#define REOPENERS	2
#define POLLERS		2
#define CHILDREN	2
#define THREADS		(WRITERS + DUPPERS + REOPENERS + POLLERS)


static const char* sMountPoint;
static int sFile = -1;
static int sFifo = -1;
static volatile int32 sStop;
static int sFailures;


static void
fail(const char* format, ...)
{
	va_list args;

	va_start(args, format);
	printf("FAIL: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	sFailures++;
}


static void*
writer(void* data)
{
	char buffer[4096];

	memset(buffer, 'w', sizeof(buffer));
	while (atomic_get((int32*)&sStop) == 0) {
		if (pwrite(sFile, buffer, sizeof(buffer), 0) < 0)
			snooze(100);
	}

	return NULL;
}


static void*
dupper(void* data)
{
	while (atomic_get((int32*)&sStop) == 0) {
		int fd = dup(sFile);
		if (fd >= 0)
			close(fd);
		else
			snooze(100);
	}

	return NULL;
}


static void*
reopener(void* data)
{
	char path[B_PATH_NAME_LENGTH];
	int slot = (int)(addr_t)data;

	snprintf(path, sizeof(path), "%s/reopen%d", sMountPoint, slot);

	while (atomic_get((int32*)&sStop) == 0) {
		/* the file exists on the volume only */
		int fd = open(path, O_WRONLY);
		if (fd < 0) {
			snooze(100);
			continue;
		}

		write(fd, path, 16);
		if (dup2(fd, slot) >= 0) {
			close(fd);
			write(slot, path, 16);
		} else
			close(fd);
	}

	return NULL;
}


static void*
poller(void* data)
{
	while (atomic_get((int32*)&sStop) == 0) {
		struct pollfd pollFD;

		pollFD.fd = sFifo;
		pollFD.events = POLLIN;
		pollFD.revents = 0;
		if (poll(&pollFD, 1, 5) < 0 || (pollFD.revents & POLLNVAL) != 0)
			snooze(100);
	}

	return NULL;
}


/*!	Starts the load in this team. \a slotBase is the first of the slots the
	reopeners dup2() to.
*/
static int
start_threads(pthread_t* threads, int slotBase)
{
	int count = 0;
	int i;

	for (i = 0; i < WRITERS; i++) {
		if (pthread_create(&threads[count], NULL, &writer, NULL) == 0)
			count++;
	}
	for (i = 0; i < DUPPERS; i++) {
		if (pthread_create(&threads[count], NULL, &dupper, NULL) == 0)
			count++;
	}
	for (i = 0; i < REOPENERS; i++) {
		if (pthread_create(&threads[count], NULL, &reopener,
				(void*)(addr_t)(slotBase + i)) == 0) {
			count++;
		}
	}
	for (i = 0; i < POLLERS; i++) {
		if (pthread_create(&threads[count], NULL, &poller, NULL) == 0)
			count++;
	}

	return count;
}


static void
child_stop(int signal)
{
	atomic_set((int32*)&sStop, 1);
}


static void
child_main(void)
{
	pthread_t threads[THREADS];
	int count;
	int i;
	int result = 0;

	signal(SIGUSR1, &child_stop);
	count = start_threads(threads, 80);

	while (atomic_get((int32*)&sStop) == 0)
		snooze(1000);

	for (i = 0; i < count; i++)
		pthread_join(threads[i], NULL);

	if (close(sFile) != 0)
		result |= 1;
	if (close(sFifo) != 0)
		result |= 2;
	for (i = 0; i < REOPENERS; i++)
		close(80 + i);

	_exit(result);
}


static void
run_round(const char* device, int round, int delay)
{
	char path[B_PATH_NAME_LENGTH];
	pthread_t threads[THREADS];
	pid_t children[CHILDREN];
	int count;
	int i;
	status_t status;
	dev_t volume;

	volume = fs_mount_volume(sMountPoint, device, "bfs", 0, NULL);
	if (volume < 0) {
		fail("round %d: mounting %s failed: %s", round, device,
			strerror(volume));
		return;
	}

	snprintf(path, sizeof(path), "%s/file", sMountPoint);
	sFile = open(path, O_RDWR | O_CREAT, 0644);
	snprintf(path, sizeof(path), "%s/fifo", sMountPoint);
	unlink(path);
	mkfifo(path, 0644);
	sFifo = open(path, O_RDWR);
	for (i = 0; i < REOPENERS; i++) {
		snprintf(path, sizeof(path), "%s/reopen%d", sMountPoint, 60 + i);
		close(open(path, O_WRONLY | O_CREAT, 0644));
		snprintf(path, sizeof(path), "%s/reopen%d", sMountPoint, 80 + i);
		close(open(path, O_WRONLY | O_CREAT, 0644));
	}
	if (sFile < 0 || sFifo < 0) {
		fail("round %d: opening the test files failed: %s", round,
			strerror(errno));
		close(sFile);
		close(sFifo);
		fs_unmount_volume(sMountPoint, B_FORCE_UNMOUNT);
		return;
	}

	atomic_set((int32*)&sStop, 0);

	fflush(stdout);
	for (i = 0; i < CHILDREN; i++) {
		children[i] = fork();
		if (children[i] == 0)
			child_main();
	}

	count = start_threads(threads, 60);

	snooze((bigtime_t)delay * 1000);

	status = fs_unmount_volume(sMountPoint, B_FORCE_UNMOUNT);
	if (status != B_OK)
		fail("round %d: the forced unmount failed: %s", round, strerror(status));

	/* let the load run into the disconnected descriptors for a moment */
	snooze(20000);

	atomic_set((int32*)&sStop, 1);
	for (i = 0; i < CHILDREN; i++) {
		if (children[i] > 0)
			kill(children[i], SIGUSR1);
	}

	for (i = 0; i < count; i++)
		pthread_join(threads[i], NULL);

	if (close(sFile) != 0)
		fail("round %d: close() of the file failed: %s", round, strerror(errno));
	if (close(sFifo) != 0)
		fail("round %d: close() of the FIFO failed: %s", round, strerror(errno));
	for (i = 0; i < REOPENERS; i++)
		close(60 + i);

	for (i = 0; i < CHILDREN; i++) {
		int childStatus;

		if (children[i] <= 0)
			continue;
		if (waitpid(children[i], &childStatus, 0) != children[i]
			|| !WIFEXITED(childStatus) || WEXITSTATUS(childStatus) != 0) {
			fail("round %d: child %d ended with status %#x", round, i,
				childStatus);
		}
	}
}


int
main(int argc, char** argv)
{
	int rounds = 20;
	int delay = 300;
	int round;

	if (argc < 3) {
		printf("usage: %s <device> <mount point> [rounds [milliseconds "
			"before the unmount]]\n", argv[0]);
		return 2;
	}

	sMountPoint = argv[2];
	if (argc > 3)
		rounds = atoi(argv[3]);
	if (argc > 4)
		delay = atoi(argv[4]);

	mkdir(sMountPoint, 0755);

	for (round = 1; round <= rounds; round++) {
		/* vary the moment of the unmount a little */
		run_round(argv[1], round, delay + (round % 7) * 13);
		if (round % 5 == 0 || round == rounds) {
			printf("round %d of %d done, %d failure%s\n", round, rounds,
				sFailures, sFailures == 1 ? "" : "s");
			fflush(stdout);
		}
	}

	printf("forced_unmount_fd_race_test: %s\n",
		sFailures == 0 ? "PASSED" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}

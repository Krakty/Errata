/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Freezing, growing and checking a BFS volume at the same time.

	A check (checkfs) keeps the journal locked from its start to its end, a
	frozen volume from the freeze to the thaw, and growing the volume needs
	the journal as well. One of them used to wait for the other with locks
	held that the other, or everyone else, needed:

	  freeze-check  A volume is frozen while it is checked, and the checking
	                thread then writes to the volume, as checkfs does when
	                its output goes there. The freeze held back the write
	                and waited for the check to end: neither returned.
	                Now the freeze fails with B_BUSY, and so does a check of
	                a frozen volume.
	  grow-frozen   Growing a frozen volume waited for the thaw with the
	                volume lock held, and statvfs() with it. Now it fails
	                with B_BUSY.
	  grow-check    The same during a check; the checking thread could not
	                get its statvfs() done then, and so not end the check.
	  freeze-clean  After a freeze under load, the super block on the device
	                must be clean and its log empty, at once and still half
	                a second later: a copy of the device then needs no log
	                replay.
	  freeze SECONDS, thaw
	                freezes the volume for a script, and thaws it.
	  superblock    prints whether the super block on DEVICE is clean and
	                its log empty (exit status 0), for a copy of a frozen
	                device.

	bfs_freeze_grow_check_test COMMAND MOUNTPOINT DEVICE [SIZE]
	MOUNTPOINT is a BFS volume on DEVICE, which the test may fill and change.
	For the grow commands the device has to be at least SIZE bytes large, and
	the volume smaller. Must be run as root.
	Exits with 0 on success, 1 on failure, 2 if the test could not run. A
	call that has not returned after 60 seconds is reported as a failure,
	on the standard output and in the system log; the test may be unable to
	exit then.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <OS.h>

#include "bfs_control.h"


#define CALL_DEADLINE (60 * 1000000LL)

static const char* sMountPoint;
static const char* sDevice;
static int sVolume = -1;
static int sFailures;
static int32 sStop;


static void
report(const char* format, ...)
{
	char buffer[512];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);

	printf("%s\n", buffer);
	fflush(stdout);
	debug_printf("bfs_freeze_grow_check_test: %s\n", buffer);
}


static void
fatal(const char* what)
{
	report("could not %s: %s", what, strerror(errno));
	exit(2);
}


static void
expect(bool condition, const char* format, ...)
{
	char buffer[400];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);

	report("%s: %s", condition ? "ok" : "FAIL", buffer);
	if (!condition)
		sFailures++;
}


// #pragma mark - calls with a deadline


struct call {
	const char*	name;
	int			(*function)(void* argument);
	void*		argument;
	int32		done;
	int			result;
	int			error;
	bigtime_t	duration;
	pthread_t	thread;
};


static void*
call_thread(void* _call)
{
	struct call* call = (struct call*)_call;
	bigtime_t start = system_time();
	call->result = call->function(call->argument);
	call->error = errno;
	call->duration = system_time() - start;
	atomic_set(&call->done, 1);
	return NULL;
}


static void
start_call(struct call* call, const char* name, int (*function)(void*),
	void* argument)
{
	memset(call, 0, sizeof(*call));
	call->name = name;
	call->function = function;
	call->argument = argument;
	if (pthread_create(&call->thread, NULL, call_thread, call) != 0)
		fatal("start a thread");
}


/*!	Waits for the call to return; if it does not, that is the end of the
	test, as the call may never return.
*/
static void
finish_call(struct call* call)
{
	bigtime_t start = system_time();
	while (atomic_get(&call->done) == 0) {
		if (system_time() - start > CALL_DEADLINE) {
			report("FAIL: %s has not returned after %d seconds", call->name,
				(int)(CALL_DEADLINE / 1000000));
			report("1 failures");
			_exit(1);
		}
		snooze(10000);
	}
	pthread_join(call->thread, NULL);
}


/*!	Runs \a function in this thread, and gives up on the test if it has not
	returned by the deadline.
*/
static void*
watchdog_thread(void* _name)
{
	bigtime_t start = system_time();
	while (atomic_get(&sStop) == 0) {
		if (system_time() - start > CALL_DEADLINE) {
			report("FAIL: %s has not returned after %d seconds",
				(const char*)_name, (int)(CALL_DEADLINE / 1000000));
			report("1 failures");
			_exit(1);
		}
		snooze(10000);
	}
	return NULL;
}


static pthread_t
start_watchdog(const char* name)
{
	pthread_t thread;
	atomic_set(&sStop, 0);
	if (pthread_create(&thread, NULL, watchdog_thread, (void*)name) != 0)
		fatal("start a thread");
	return thread;
}


static void
stop_watchdog(pthread_t thread)
{
	atomic_set(&sStop, 1);
	pthread_join(thread, NULL);
}


// #pragma mark - the volume


static int
freeze(void* _seconds)
{
	struct bfs_freeze freeze;
	freeze.timeout = (uint32)(addr_t)_seconds;
	return ioctl(sVolume, BFS_IOCTL_FREEZE, &freeze, sizeof(freeze));
}


static int
thaw(void)
{
	return ioctl(sVolume, BFS_IOCTL_THAW);
}


static int
grow(void* _size)
{
	uint64 size = *(uint64*)_size;
	return ioctl(sVolume, BFS_IOCTL_RESIZE, &size, sizeof(size));
}


static int
stat_volume(void* _unused)
{
	struct statvfs info;
	return statvfs(sMountPoint, &info);
}


static void
start_check(struct check_control* control)
{
	memset(control, 0, sizeof(*control));
	control->magic = BFS_IOCTL_CHECK_MAGIC;
	if (ioctl(sVolume, BFS_IOCTL_START_CHECKING, control, sizeof(*control))
			!= 0) {
		fatal("start a check");
	}
}


static void
finish_check(struct check_control* control)
{
	int nodes = 0;
	while (ioctl(sVolume, BFS_IOCTL_CHECK_NEXT_NODE, control,
			sizeof(*control)) == 0) {
		nodes++;
	}
	if (ioctl(sVolume, BFS_IOCTL_STOP_CHECKING, control, sizeof(*control))
			!= 0) {
		fatal("stop the check");
	}
	report("the check visited %d nodes", nodes);
}


static int
write_file(const char* name, size_t size)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%s", sMountPoint, name);
	int file = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (file < 0)
		return -1;

	char buffer[4096];
	memset(buffer, 'f', sizeof(buffer));
	int result = 0;
	for (size_t done = 0; done < size && result == 0; done += sizeof(buffer)) {
		if (write(file, buffer, sizeof(buffer)) != (ssize_t)sizeof(buffer))
			result = -1;
	}
	close(file);
	return result;
}


// #pragma mark - the tests


static void
test_freeze_check(void)
{
	// some nodes to visit
	for (int i = 0; i < 20; i++) {
		char name[32];
		snprintf(name, sizeof(name), "node-%d", i);
		if (write_file(name, 4096) != 0)
			fatal("create a file");
	}

	struct check_control control;
	start_check(&control);

	struct call freezing;
	start_call(&freezing, "freezing the volume during a check", freeze,
		(void*)(addr_t)10);
	snooze(1000000);

	// the checking thread writes to the volume, as checkfs does when its
	// output goes there
	pthread_t watchdog = start_watchdog("write() of the checking thread, "
		"while a freeze waits for its check");
	int result = write_file("check-output", 16 * 4096);
	stop_watchdog(watchdog);
	expect(result == 0, "the checking thread writes to the volume");

	watchdog = start_watchdog("the check, while a freeze waits for it");
	finish_check(&control);
	stop_watchdog(watchdog);

	finish_call(&freezing);
	expect(freezing.result != 0 && freezing.error == EBUSY
			&& freezing.duration < 5000000,
		"freezing during a check fails with B_BUSY (%s after %.2f s)",
		freezing.result == 0 ? "no error" : strerror(freezing.error),
		freezing.duration / 1e6);
	if (freezing.result == 0)
		thaw();

	// and the other way around
	if (freeze((void*)(addr_t)20) != 0)
		fatal("freeze the volume");
	memset(&control, 0, sizeof(control));
	control.magic = BFS_IOCTL_CHECK_MAGIC;
	bigtime_t start = system_time();
	result = ioctl(sVolume, BFS_IOCTL_START_CHECKING, &control,
		sizeof(control));
	int error = errno;
	bigtime_t duration = system_time() - start;
	expect(result != 0 && error == EBUSY && duration < 5000000,
		"checking a frozen volume fails with B_BUSY (%s after %.2f s)",
		result == 0 ? "no error" : strerror(error), duration / 1e6);
	if (result == 0)
		finish_check(&control);
	if (thaw() != 0)
		fatal("thaw the volume");

	// both work again
	start_check(&control);
	finish_check(&control);
	expect(freeze((void*)(addr_t)20) == 0, "freezing after the check");
	expect(thaw() == 0, "thawing");
}


static void
test_grow(uint64 size, bool frozen)
{
	const char* state = frozen ? "a frozen volume" : "a volume that is checked";
	struct statvfs before;
	if (statvfs(sMountPoint, &before) != 0)
		fatal("statvfs");

	struct check_control control;
	if (frozen) {
		if (freeze((void*)(addr_t)20) != 0)
			fatal("freeze the volume");
	} else
		start_check(&control);

	struct call growing;
	start_call(&growing, "growing the volume", grow, &size);
	snooze(1000000);

	// what df does; while a check runs, the checking thread does it, which
	// has to end the check
	bigtime_t start = system_time();
	pthread_t watchdog = start_watchdog("statvfs(), while the volume is "
		"to be grown");
	int result = stat_volume(NULL);
	stop_watchdog(watchdog);
	bigtime_t duration = system_time() - start;
	expect(result == 0 && duration < 2000000,
		"statvfs() while %s is to be grown takes %.2f s", state,
		duration / 1e6);

	if (frozen) {
		if (thaw() != 0)
			report("thaw: %s", strerror(errno));
	} else
		finish_check(&control);

	finish_call(&growing);
	expect(growing.result != 0 && growing.error == EBUSY
			&& growing.duration < 5000000,
		"growing %s fails with B_BUSY (%s after %.2f s)", state,
		growing.result == 0 ? "no error" : strerror(growing.error),
		growing.duration / 1e6);

	struct statvfs between;
	if (statvfs(sMountPoint, &between) != 0)
		fatal("statvfs");
	if (growing.result != 0) {
		expect(between.f_blocks == before.f_blocks,
			"the volume has not grown");

		// and now it works
		expect(grow(&size) == 0, "growing the volume afterwards (%s)",
			strerror(errno));
	}

	struct statvfs after;
	if (statvfs(sMountPoint, &after) != 0)
		fatal("statvfs");
	expect(after.f_blocks > before.f_blocks
			&& after.f_blocks * after.f_bsize <= size
			&& (after.f_blocks + 1) * after.f_bsize > size,
		"the volume has %" B_PRIu64 " blocks of %lu bytes, before %" B_PRIu64,
		(uint64)after.f_blocks, (unsigned long)after.f_bsize,
		(uint64)before.f_blocks);
	expect(write_file("after-grow", 64 * 4096) == 0,
		"writing to the grown volume");
}


// The fields of the BFS super block that tell whether a replay is needed
struct super_block_start {
	char	name[32];
	int32	magic1;
	int32	fs_byte_order;
	uint32	block_size;
	uint32	block_shift;
	int64	num_blocks;
	int64	used_blocks;
	int32	inode_size;
	int32	magic2;
	int32	blocks_per_ag;
	int32	ag_shift;
	int32	num_ags;
	int32	flags;
	int32	log_blocks[2];
	int64	log_start;
	int64	log_end;
};

#define SUPER_BLOCK_DISK_CLEAN 0x434c454e	/* 'CLEN' */


/*!	Returns whether the super block on the device is clean, and its log
	empty.
*/
static bool
super_block_clean(const char* device, bool print)
{
	int fd = open(device, O_RDONLY);
	if (fd < 0)
		fatal("open the device");

	char buffer[1024];
	if (pread(fd, buffer, sizeof(buffer), 0) != (ssize_t)sizeof(buffer))
		fatal("read the super block");
	close(fd);

	struct super_block_start superBlock;
	memcpy(&superBlock, buffer + 512, sizeof(superBlock));
	bool clean = superBlock.flags == SUPER_BLOCK_DISK_CLEAN
		&& superBlock.log_start == superBlock.log_end;
	if (print || !clean) {
		report("super block on the device: flags %#" B_PRIx32 " (%s), log "
			"start %" B_PRId64 ", end %" B_PRId64, superBlock.flags,
			superBlock.flags == SUPER_BLOCK_DISK_CLEAN ? "clean" : "dirty",
			superBlock.log_start, superBlock.log_end);
	}
	return clean;
}


static void*
churn_thread(void* _index)
{
	int index = (int)(addr_t)_index;
	char name[64];
	for (int i = 0; atomic_get(&sStop) == 0; i++) {
		snprintf(name, sizeof(name), "churn-%d-%d", index, i % 50);
		char path[B_PATH_NAME_LENGTH];
		snprintf(path, sizeof(path), "%s/%s", sMountPoint, name);
		if (i % 3 == 2)
			unlink(path);
		else
			write_file(name, (i % 7 + 1) * 4096);
	}
	return NULL;
}


static void
test_freeze_clean(int rounds)
{
	pthread_t threads[4];
	atomic_set(&sStop, 0);
	for (int i = 0; i < 4; i++) {
		if (pthread_create(&threads[i], NULL, churn_thread,
				(void*)(addr_t)i) != 0) {
			fatal("start a thread");
		}
	}

	int dirty = 0;
	int dirtyLater = 0;
	for (int round = 0; round < rounds; round++) {
		snooze(200000 + (round % 5) * 130000);

		if (freeze((void*)(addr_t)30) != 0)
			fatal("freeze the volume");
		if (!super_block_clean(sDevice, false))
			dirty++;
		snooze(500000);
		if (!super_block_clean(sDevice, false))
			dirtyLater++;
		if (thaw() != 0)
			fatal("thaw the volume");
	}

	atomic_set(&sStop, 1);
	for (int i = 0; i < 4; i++)
		pthread_join(threads[i], NULL);

	expect(dirty == 0, "%d of %d freezes left a log to replay on the device",
		dirty, rounds);
	expect(dirtyLater == 0, "%d of %d still had one half a second later",
		dirtyLater, rounds);
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		printf("usage: %s COMMAND MOUNTPOINT [DEVICE [SIZE]]\n", argv[0]);
		return 2;
	}
	const char* command = argv[1];
	sMountPoint = argv[2];
	sDevice = argc > 3 ? argv[3] : NULL;
	uint64 size = argc > 4 ? strtoull(argv[4], NULL, 0) : 0;

	if (strcmp(command, "superblock") == 0)
		return super_block_clean(argv[2], true) ? 0 : 1;

	sVolume = open(sMountPoint, O_RDONLY);
	if (sVolume < 0)
		fatal("open the mount point");

	if (strcmp(command, "freeze") == 0) {
		if (freeze((void*)(addr_t)(argc > 3 ? atoi(argv[3]) : 60)) != 0)
			fatal("freeze the volume");
		return 0;
	}
	if (strcmp(command, "thaw") == 0) {
		if (thaw() != 0)
			fatal("thaw the volume");
		return 0;
	}

	if (strcmp(command, "freeze-check") == 0)
		test_freeze_check();
	else if (strcmp(command, "grow-frozen") == 0 && size != 0)
		test_grow(size, true);
	else if (strcmp(command, "grow-check") == 0 && size != 0)
		test_grow(size, false);
	else if (strcmp(command, "freeze-clean") == 0 && sDevice != NULL)
		test_freeze_clean(size != 0 ? (int)size : 40);
	else {
		printf("unknown command, or missing argument\n");
		return 2;
	}

	report("%d failures", sFailures);
	return sFailures != 0;
}

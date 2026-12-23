/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	thread_affinity_blocked_pinned_test [rounds]: changes the CPU affinity
	of a thread that is pinned to a CPU and blocked.

	A thread can block while it is pinned to its CPU (waiting for a lock or
	a page while it works on its translation map, for instance). When its
	affinity mask was changed then to one without the CPU, the scheduler
	took its core away, as it does for a blocked thread that is not pinned
	and gets a core of its mask when it wakes up. A pinned thread goes back
	to the run queue of its CPU and has to keep the core of that one: with
	assertions the kernel stopped when it woke up,

	  PANIC: ASSERT FAILED (scheduler.cpp): threadData->Core() != NULL

	Needs the scheduler_pin_test driver (src/tests/add-ons/kernel/drivers/
	scheduler), in which a thread works for 0.1 ms and sleeps for 20 ms in
	turns while it is pinned to CPU A. The main thread gives it the masks
	"CPU B" (of another core) and "CPU A" in turns meanwhile, B last. The
	thread has to stay alive and working while it is pinned, and to run on
	CPU B, and only there, soon after it has been unpinned: the mask counts
	again then.

	Prints PASS, FAIL or SKIPPED (no driver, or one core only) and exits
	with status 0, 1 or 2. A kernel without the fix does not get to print
	anything.
*/


#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <scheduler_pin_test.h>


extern "C" int _kern_get_cpu();
extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxCPUs = 256;
static const bigtime_t kPinnedTime = 1500000;
static const bigtime_t kSleep = 20000;
static const bigtime_t kLimit = 250000;
	// how long the thread may take to get to CPU B when it is unpinned

struct test_thread {
	int			fd;
	int32		cpuA;
	int32		cpuB;
	status_t	error;
	int32		unpinned;
	int32		stop;
	bigtime_t	unpinnedAt;
	bigtime_t	arrivedAt;
	int64		elsewhere;
		// times it was seen on another CPU than B after it got there
};


static status_t
set_mask(thread_id thread, int32 cpu)
{
	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	mask[cpu / 32] |= 1u << (cpu % 32);
	return _kern_set_thread_affinity(thread, mask, sizeof(mask));
}


static status_t
pinned_sleeper(void* cookie)
{
	test_thread* self = (test_thread*)cookie;

	self->error = set_mask(find_thread(NULL), self->cpuA);
	if (self->error != B_OK)
		return self->error;

	scheduler_pin_test_run run;
	run.cpu = self->cpuA;
	run.work = 100;
	run.sleep = kSleep;
	run.duration = kPinnedTime;

	// the mask takes effect when the thread is rescheduled: try until
	// this is CPU A
	bigtime_t giveUp = system_time() + 5000000;
	while (true) {
		if (ioctl(self->fd, SCHEDULER_PIN_TEST_RUN, &run, sizeof(run)) == 0) {
			self->error = B_OK;
			break;
		}
		self->error = errno;
		if (self->error != B_BUSY || system_time() >= giveUp)
			return self->error;
		snooze(1000);
	}

	// no longer pinned: the mask set meanwhile counts
	self->unpinnedAt = system_time();
	atomic_set(&self->unpinned, 1);
	while (atomic_get(&self->stop) == 0) {
		int32 cpu = _kern_get_cpu();
		if (cpu == self->cpuB) {
			if (self->arrivedAt == 0)
				self->arrivedAt = system_time();
		} else if (self->arrivedAt != 0)
			self->elsewhere++;
	}

	return B_OK;
}


/*!	Finds a CPU of another core than the one of CPU 0. */
static int32
find_other_core_cpu(int32 cpuCount)
{
	uint32 count = 0;
	get_cpu_topology_info(NULL, &count);
	cpu_topology_node_info* nodes = new cpu_topology_node_info[count];
	if (get_cpu_topology_info(nodes, &count) != B_OK)
		return -1;

	// the nodes are in the order of a walk through the tree
	int32 coreOfCPU[kMaxCPUs];
	for (int32 i = 0; i < cpuCount; i++)
		coreOfCPU[i] = -1;
	int32 core = -1;
	for (uint32 i = 0; i < count; i++) {
		if (nodes[i].type == B_TOPOLOGY_CORE)
			core++;
		else if (nodes[i].type == B_TOPOLOGY_SMT
			&& (int32)nodes[i].id < cpuCount) {
			coreOfCPU[nodes[i].id] = core;
		}
	}
	delete[] nodes;

	for (int32 i = cpuCount - 1; i > 0; i--) {
		if (coreOfCPU[i] != coreOfCPU[0])
			return i;
	}
	return -1;
}


int
main(int argc, char** argv)
{
	const int32 rounds = argc > 1 ? atoi(argv[1]) : 5;

	system_info info;
	get_system_info(&info);
	int32 cpuCount = info.cpu_count;
	if (cpuCount > kMaxCPUs)
		cpuCount = kMaxCPUs;

	const int32 cpuA = 0;
	const int32 cpuB = find_other_core_cpu(cpuCount);
	if (cpuB < 0) {
		printf("SKIPPED: needs two cores\n");
		return 2;
	}

	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);

	const char* path = "/dev/" SCHEDULER_PIN_TEST_DEVICE;
	int64 changes = 0;
	bigtime_t longest = 0;
	for (int32 round = 0; round < rounds; round++) {
		test_thread data;
		memset(&data, 0, sizeof(data));
		data.cpuA = cpuA;
		data.cpuB = cpuB;
		data.fd = open(path, O_RDWR);
		if (data.fd < 0) {
			printf("SKIPPED: %s: %s\n", path, strerror(errno));
			return 2;
		}

		thread_id thread = spawn_thread(pinned_sleeper, "pinned sleeper",
			B_NORMAL_PRIORITY, &data);
		if (thread < 0 || resume_thread(thread) != B_OK) {
			printf("FAIL: can't start a thread\n");
			return 1;
		}

		// wait until it is pinned and has slept once
		int64 progress = 0;
		bigtime_t giveUp = system_time() + 6000000;
		while (progress < 2 && atomic_get(&data.unpinned) == 0
			&& system_time() < giveUp) {
			snooze(1000);
			ioctl(data.fd, SCHEDULER_PIN_TEST_GET_PROGRESS, &progress,
				sizeof(progress));
		}
		if (progress < 2) {
			status_t status = data.error;
			printf("FAIL: round %d: the thread did not get pinned to CPU "
				"%d: %s\n", (int)round, (int)cpuA, strerror(status));
			return 1;
		}

		// It sleeps for 20 ms and works for 0.1 ms: nearly every change
		// finds it blocked. An odd number of changes, so that B is last.
		int32 errors = 0;
		int64 pinnedProgress = progress;
		for (int32 i = 0; atomic_get(&data.unpinned) == 0; i++) {
			if (set_mask(thread, i % 2 == 0 ? cpuB : cpuA) != B_OK)
				errors++;
			changes++;
			snooze(3000);
		}
		if (set_mask(thread, cpuB) != B_OK)
			errors++;
		ioctl(data.fd, SCHEDULER_PIN_TEST_GET_PROGRESS, &pinnedProgress,
			sizeof(pinnedProgress));

		// unpinned now: it has to move to CPU B, and to stay
		snooze(kLimit + 250000);
		atomic_set(&data.stop, 1);
		status_t result = B_ERROR;
		wait_for_thread(thread, &result);
		close(data.fd);

		const bigtime_t took = data.arrivedAt - data.unpinnedAt;
		if (errors != 0 || result != B_OK
			|| pinnedProgress < kPinnedTime / kSleep / 2) {
			printf("FAIL: round %d: %d errors setting the mask, the thread "
				"returned \"%s\" and worked %lld times while pinned\n",
				(int)round, (int)errors, strerror(result),
				(long long)pinnedProgress);
			return 1;
		}
		if (data.arrivedAt == 0 || took > kLimit || data.elsewhere != 0) {
			printf("FAIL: round %d: unpinned with the mask \"CPU %d\", the "
				"thread %s, and was seen on other CPUs %lld times after "
				"that\n", (int)round, (int)cpuB, data.arrivedAt == 0
					? "did not get there" : took > kLimit
						? "got there late" : "got there in time",
				(long long)data.elsewhere);
			return 1;
		}
		if (took > longest)
			longest = took;
	}

	printf("PASS: %lld affinity changes of a thread pinned to CPU %d and "
		"blocked, in %d rounds; unpinned, it ran on CPU %d after at most "
		"%.3f ms and stayed there\n", (long long)changes, (int)cpuA,
		(int)rounds, (int)cpuB, longest / 1e3);
	return 0;
}

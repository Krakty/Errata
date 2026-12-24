/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	cpu_disable_affinity_test [rounds]: threads with a CPU mask while CPUs
	are disabled and enabled.

	The thread that is watched tells which CPU it is on every time round
	its loop (_kern_get_cpu()), and "runs on a CPU" below means that it was
	seen there, not just that it got somewhere.

	Moving: a thread that may use CPU A and CPU B of another core is ready
	in the run queue of A's core when A is disabled. It has to run on B. A
	core that has other CPUs keeps its run queue; those must not run the
	thread, and it stayed in the queue until A was enabled again. That
	took a core with three or more CPUs (in QEMU "-smp
	8,sockets=1,cores=2,threads=4"): the last CPU of a core takes any
	thread, and the thread then moved on from there. Skipped if no core
	has two CPUs.

	Coming back: a thread that may use CPU A only runs elsewhere while A
	is disabled, as it has no CPU otherwise. When A is enabled again it has
	to run there, also if it was waiting in the run queue of another core
	at that moment, behind the three threads per CPU that keep all CPUs
	busy during this part. The CPUs of a core with several CPUs left it
	alone then, and it did not run again.

	A mask that cannot be set is a failure, too: the test would not test
	anything then. (It used to clear the mask of a thread that got stuck
	with an empty mask, which the kernel refuses, and did not notice.)

	Must run as root. Leaves all CPUs enabled. Prints PASS, FAIL or SKIPPED
	and exits with status 0, 1 or 0.
*/


#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


extern "C" int _kern_get_cpu();
extern "C" status_t _kern_set_cpu_enabled(int32 cpu, bool enabled);
extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxCPUs = 256;
static const bigtime_t kWait = 1000000;
	// how long to look for a thread to run again
static const bigtime_t kLimit = 250000;
	// how long it may take

static int64 sProgress;
static int32 sCPU = -1;
	// where the bound spinner saw itself last
static int32 sCoreOfCPU[kMaxCPUs];


static status_t
spinner(void* cookie)
{
	int64* progress = (int64*)cookie;
	while (true)
		atomic_add64(progress, 1);
	return B_OK;
}


/*!	The thread that is watched: says where it is. */
static status_t
bound_spinner(void* cookie)
{
	int64* progress = (int64*)cookie;
	while (true) {
		atomic_set(&sCPU, _kern_get_cpu());
		atomic_add64(progress, 1);
	}
	return B_OK;
}


static status_t
set_mask(thread_id thread, int32 cpu1, int32 cpu2)
{
	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	if (cpu1 >= 0)
		mask[cpu1 / 32] |= 1u << (cpu1 % 32);
	if (cpu2 >= 0)
		mask[cpu2 / 32] |= 1u << (cpu2 % 32);
	return _kern_set_thread_affinity(thread, mask, sizeof(mask));
}


/*!	Lets the thread use all CPUs again. (The kernel refuses a mask without
	a CPU; one with all enabled CPUs stands for none.)
*/
static status_t
clear_mask(thread_id thread, int32 cpuCount)
{
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	for (int32 i = 0; i < cpuCount; i++)
		mask[i / 32] |= 1u << (i % 32);
	return _kern_set_thread_affinity(thread, mask, sizeof(mask));
}


/*!	Returns how long it takes until \a progress changes, \c kWait at most. */
static bigtime_t
time_until_progress(int64* progress)
{
	int64 before = atomic_get64(progress);
	bigtime_t start = system_time();
	bigtime_t waited = 0;
	while (atomic_get64(progress) == before && waited < kWait) {
		snooze(500);
		waited = system_time() - start;
	}
	return atomic_get64(progress) == before ? kWait : waited;
}


/*!	Returns how long it takes until the bound spinner has seen itself on
	\a cpu, \c kWait at most. What it saw before does not count.
*/
static bigtime_t
time_until_on_cpu(int32 cpu)
{
	atomic_set(&sCPU, -1);
	bigtime_t start = system_time();
	bigtime_t waited = 0;
	while (atomic_get(&sCPU) != cpu && waited < kWait) {
		snooze(500);
		waited = system_time() - start;
	}
	return atomic_get(&sCPU) == cpu ? waited : kWait;
}


static bool
find_cpus(int32 cpuCount, int32& a, int32& b)
{
	uint32 count = 0;
	get_cpu_topology_info(NULL, &count);
	cpu_topology_node_info* nodes = new cpu_topology_node_info[count];
	if (get_cpu_topology_info(nodes, &count) != B_OK)
		return false;

	// the nodes are in the order of a walk through the tree
	int32 core = -1;
	for (int32 i = 0; i < cpuCount; i++)
		sCoreOfCPU[i] = -1;
	for (uint32 i = 0; i < count; i++) {
		if (nodes[i].type == B_TOPOLOGY_CORE)
			core++;
		else if (nodes[i].type == B_TOPOLOGY_SMT
			&& (int32)nodes[i].id < cpuCount) {
			sCoreOfCPU[nodes[i].id] = core;
		}
	}
	delete[] nodes;

	// A: a CPU of the core with the most CPUs, if that is more than one,
	// B: a CPU of another core
	a = b = -1;
	int32 most = 1;
	for (int32 i = 0; i < cpuCount; i++) {
		int32 siblings = 0;
		for (int32 k = 0; k < cpuCount; k++) {
			if (sCoreOfCPU[k] == sCoreOfCPU[i])
				siblings++;
		}
		if (siblings > most) {
			most = siblings;
			a = i;
		}
	}
	for (int32 i = 0; i < cpuCount && a >= 0; i++) {
		if (sCoreOfCPU[i] != sCoreOfCPU[a]) {
			b = i;
			break;
		}
	}
	return a >= 0 && b >= 0;
}


static bool
run_moving_case(thread_id thread, int32 a, int32 b, int32 rounds)
{
	bigtime_t longest = 0;
	int32 late = 0;
	for (int32 round = 0; round < rounds; round++) {
		// the thread runs on A, and may then use B as well
		if (set_mask(thread, a, -1) != B_OK
			|| time_until_on_cpu(a) >= kWait) {
			printf("FAIL: moving: round %d: the thread does not run on CPU "
				"%d\n", (int)round, (int)a);
			return false;
		}
		if (set_mask(thread, a, b) != B_OK) {
			printf("FAIL: moving: round %d: can't set the mask\n",
				(int)round);
			return false;
		}

		// this thread goes to A to disable it and preempts the other one,
		// which then waits in the run queue of A's core
		status_t status = _kern_set_cpu_enabled(a, false);
		if (status != B_OK) {
			printf("FAIL: moving: disabling CPU %d: %s\n", (int)a,
				strerror(status));
			return false;
		}
		bigtime_t waited = time_until_on_cpu(b);
		_kern_set_cpu_enabled(a, true);

		if (waited > longest)
			longest = waited;
		if (waited > kLimit)
			late++;
	}

	printf("%s: moving: thread on CPUs %d and %d, CPU %d disabled %d times: "
		"it ran on CPU %d after at most %.3f s%s, %d times later than "
		"%.3f s\n", late == 0 ? "PASS" : "FAIL", (int)a, (int)b, (int)a,
		(int)rounds, (int)b, longest / 1e6,
		longest >= kWait ? " (not at all)" : "", (int)late, kLimit / 1e6);
	return late == 0;
}


static bool
run_coming_back_case(thread_id thread, int32 a, int32 cpuCount, int32 rounds)
{
	// keep the CPUs busy, so that the thread spends most of its time in a
	// run queue
	const int32 hogCount = 3 * cpuCount;
	thread_id* hogs = new thread_id[hogCount];
	int64 unused = 0;
	for (int32 i = 0; i < hogCount; i++) {
		hogs[i] = spawn_thread(spinner, "hog", B_NORMAL_PRIORITY, &unused);
		if (hogs[i] >= 0)
			resume_thread(hogs[i]);
	}

	bigtime_t longest = 0;
	int32 late = 0;
	int32 elsewhere = 0;
	bool failed = false;
	for (int32 round = 0; round < rounds && !failed; round++) {
		if (set_mask(thread, a, -1) != B_OK) {
			printf("FAIL: coming back: round %d: can't set the mask\n",
				(int)round);
			failed = true;
			break;
		}
		status_t status = _kern_set_cpu_enabled(a, false);
		if (status != B_OK) {
			printf("FAIL: coming back: disabling CPU %d: %s\n", (int)a,
				strerror(status));
			failed = true;
			break;
		}
		// now it runs wherever there is room
		snooze(20000 + round % 7 * 1000);

		// It has to run again, and on CPU A, the only one of its mask:
		// one that just goes on where it was has not come back.
		_kern_set_cpu_enabled(a, true);
		bigtime_t waited = time_until_on_cpu(a);

		if (waited > longest)
			longest = waited;
		if (waited > kLimit)
			late++;
		if (waited >= kWait && time_until_progress(&sProgress) < kWait)
			elsewhere++;

		// a thread that got stuck: put it into a run queue anew
		if (clear_mask(thread, cpuCount) != B_OK) {
			printf("FAIL: coming back: round %d: can't clear the mask\n",
				(int)round);
			failed = true;
		}
		snooze(5000);
	}

	for (int32 i = 0; i < hogCount; i++) {
		if (hogs[i] >= 0)
			kill_thread(hogs[i]);
	}
	delete[] hogs;
	if (failed)
		return false;

	printf("%s: coming back: thread on CPU %d, which was disabled and "
		"enabled %d times: it ran there again after at most %.3f s%s, %d "
		"times later than %.3f s, %d of them while it was running on "
		"another CPU\n", late == 0 ? "PASS" : "FAIL", (int)a, (int)rounds,
		longest / 1e6, longest >= kWait ? " (not at all)" : "", (int)late,
		kLimit / 1e6, (int)elsewhere);
	return late == 0;
}


int
main(int argc, char** argv)
{
	int32 rounds = argc > 1 ? atoi(argv[1]) : 20;

	system_info info;
	get_system_info(&info);
	int32 cpuCount = info.cpu_count;
	if (cpuCount > kMaxCPUs)
		cpuCount = kMaxCPUs;

	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);

	thread_id thread = spawn_thread(bound_spinner, "bound spinner",
		B_NORMAL_PRIORITY, &sProgress);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		printf("FAIL: can't start a thread\n");
		return 1;
	}

	bool failed = false;
	int32 a = -1;
	int32 b = -1;
	if (find_cpus(cpuCount, a, b)) {
		if (!run_moving_case(thread, a, b, rounds))
			failed = true;
	} else {
		printf("SKIPPED: moving: needs a core with two CPUs and a second "
			"core\n");
	}
	fflush(stdout);

	if (cpuCount >= 2) {
		// a CPU that shares its core, if there is one
		if (a < 0)
			a = cpuCount - 1;
		if (!run_coming_back_case(thread, a, cpuCount, rounds))
			failed = true;
	} else
		printf("SKIPPED: coming back: needs two CPUs\n");
	fflush(stdout);

	kill_thread(thread);
	for (int32 i = 0; i < cpuCount; i++)
		_kern_set_cpu_enabled(i, true);

	return failed ? 1 : 0;
}

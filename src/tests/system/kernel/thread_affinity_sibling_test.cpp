/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	thread_affinity_sibling_test [seconds]: moves a thread between two CPUs
	of one core (two hardware threads) with its CPU mask, while it wakes up
	every 0.2 ms.

	The CPUs of a core share a run queue, and only the one that is asked to
	run a thread looks into it. If the thread's mask changes to the other
	CPU while it is waiting there, the CPU that was asked finds nothing it
	may run, and the other one, idle, was never told: the thread stayed in
	the queue until something else made that CPU reschedule.

	The test fails if the thread makes no progress for 250 ms. Needs a core
	with two CPUs (in QEMU "-smp 8,sockets=1,cores=4,threads=2") and
	another core. A mask that cannot be set is a failure. Prints PASS, FAIL
	or SKIPPED and exits with status 0, 1 or 0.
*/


#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxCPUs = 256;
static const bigtime_t kLimit = 250000;

static int64 sProgress;
static volatile bool sStop;


static status_t
sleeper(void*)
{
	while (!sStop) {
		atomic_add64(&sProgress, 1);
		snooze(200);
	}
	return B_OK;
}


static status_t
set_mask(thread_id thread, int32 cpu)
{
	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	mask[cpu / 32] |= 1u << (cpu % 32);
	return _kern_set_thread_affinity(thread, mask, sizeof(mask));
}


/*!	Finds two CPUs of one core, and one of another core. */
static bool
find_cpus(int32 cpuCount, int32& first, int32& second, int32& other)
{
	uint32 count = 0;
	get_cpu_topology_info(NULL, &count);
	cpu_topology_node_info* nodes = new cpu_topology_node_info[count];
	if (get_cpu_topology_info(nodes, &count) != B_OK)
		return false;

	// the nodes are in the order of a walk through the tree
	int32 coreOfCPU[kMaxCPUs];
	int32 core = -1;
	for (int32 i = 0; i < cpuCount; i++)
		coreOfCPU[i] = -1;
	for (uint32 i = 0; i < count; i++) {
		if (nodes[i].type == B_TOPOLOGY_CORE)
			core++;
		else if (nodes[i].type == B_TOPOLOGY_SMT
			&& (int32)nodes[i].id < cpuCount) {
			coreOfCPU[nodes[i].id] = core;
		}
	}
	delete[] nodes;

	first = second = other = -1;
	for (int32 i = 0; i < cpuCount && second < 0; i++) {
		for (int32 k = i + 1; k < cpuCount; k++) {
			if (coreOfCPU[k] == coreOfCPU[i]) {
				first = i;
				second = k;
				break;
			}
		}
	}
	for (int32 i = 0; i < cpuCount && first >= 0; i++) {
		if (coreOfCPU[i] != coreOfCPU[first]) {
			other = i;
			break;
		}
	}
	return second >= 0 && other >= 0;
}


int
main(int argc, char** argv)
{
	int32 seconds = argc > 1 ? atoi(argv[1]) : 5;

	system_info info;
	get_system_info(&info);
	int32 cpuCount = info.cpu_count;
	if (cpuCount > kMaxCPUs)
		cpuCount = kMaxCPUs;

	int32 cpus[2];
	int32 other;
	if (!find_cpus(cpuCount, cpus[0], cpus[1], other)) {
		printf("SKIPPED: needs a core with two CPUs and a second core\n");
		return 0;
	}

	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);

	thread_id thread = spawn_thread(sleeper, "sleeper", B_NORMAL_PRIORITY,
		NULL);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		printf("FAIL: can't start a thread\n");
		return 1;
	}

	int64 changes = 0;
	int32 errors = 0;
	int32 stalls = 0;
	bigtime_t longest = 0;
	int64 last = atomic_get64(&sProgress);
	bigtime_t lastChange = system_time();
	bigtime_t end = lastChange + seconds * 1000000LL;
	bigtime_t now;
	while ((now = system_time()) < end) {
		int64 current = atomic_get64(&sProgress);
		if (current != last) {
			last = current;
			lastChange = now;
		} else if (now - lastChange > kLimit) {
			stalls++;
			// get it going again: on another core it is put into a run
			// queue anew, and wait until it is back
			if (set_mask(thread, other) != B_OK)
				errors++;
			while (atomic_get64(&sProgress) == last && system_time() < end)
				snooze(1000);
			now = system_time();
			if (now - lastChange > longest)
				longest = now - lastChange;
			last = atomic_get64(&sProgress);
			lastChange = now;
		}

		if (set_mask(thread, cpus[changes % 2]) != B_OK)
			errors++;
		changes++;
		snooze(100);
	}

	sStop = true;
	set_mask(thread, other);
	status_t result;
	wait_for_thread(thread, &result);

	printf("%s: thread moved %lld times between CPUs %d and %d of one core: "
		"%d times no progress for more than %.3f s, at most %.3f s; the "
		"mask could not be set %d times\n",
		stalls == 0 && errors == 0 ? "PASS" : "FAIL", (long long)changes,
		(int)cpus[0], (int)cpus[1], (int)stalls, kLimit / 1e6, longest / 1e6,
		(int)errors);
	return stalls == 0 && errors == 0 ? 0 : 1;
}

/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Changes the CPU affinity of threads that are ready to run while pinned
	to a CPU.

	A thread is pinned to its CPU while it works on its translation map
	(page faults, mmap(), munmap()). If it is preempted then, it waits in
	the run queue of that CPU, not of the core. When its affinity mask was
	changed at that moment to one without the CPU, the scheduler assigned
	it to another core but put it back into the same CPU's run queue, and
	the CPU then ran a thread of a foreign core: with assertions,

	  PANIC: ASSERT FAILED (scheduler.cpp): nextThreadData->Core() == core

	and without them wrong load accounting of both cores.
	scheduler_cpu_count_test hit this once in some thirty runs. Here twice
	as many threads as there are CPUs map, touch and unmap memory all the
	time, so that some of them are always ready and pinned, while the main
	thread gives each of them one CPU after the other.

	usage: thread_affinity_pinned_test [seconds]
	Exits with 0, if the threads are still alive and working at the end.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <OS.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxThreads = 64;
static const size_t kPages = 16;

static volatile bool sStop;
static int64 sRounds[kMaxThreads];


static status_t
worker(void* data)
{
	const int32 index = (int32)(addr_t)data;
	const size_t size = kPages * B_PAGE_SIZE;

	while (!sStop) {
		char* memory = (char*)mmap(NULL, size, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (memory == MAP_FAILED)
			return B_NO_MEMORY;
		for (size_t i = 0; i < size; i += B_PAGE_SIZE)
			memory[i] = 1;
		munmap(memory, size);
		atomic_add64(&sRounds[index], 1);
	}

	return B_OK;
}


int
main(int argc, char** argv)
{
	const int seconds = argc > 1 ? atoi(argv[1]) : 20;

	system_info info;
	get_system_info(&info);
	const int32 cpus = info.cpu_count;
	if (cpus < 2) {
		printf("PASS: skipped, needs two CPUs\n");
		return 0;
	}

	int32 threadCount = cpus * 2;
	if (threadCount > kMaxThreads)
		threadCount = kMaxThreads;

	thread_id threads[kMaxThreads];
	for (int32 i = 0; i < threadCount; i++) {
		threads[i] = spawn_thread(worker, "pinned affinity",
			B_NORMAL_PRIORITY, (void*)(addr_t)i);
		if (threads[i] < 0) {
			printf("FAIL: spawn_thread(): %s\n", strerror(threads[i]));
			return 1;
		}
		resume_thread(threads[i]);
	}

	const bigtime_t end = system_time() + seconds * 1000000LL;
	int64 changes = 0;
	int32 errors = 0;
	while (system_time() < end) {
		uint32 mask[64];
		memset(mask, 0, sizeof(mask));
		const int32 cpu = (changes / threadCount + changes) % cpus;
		mask[cpu / 32] |= 1u << (cpu % 32);
		if (_kern_set_thread_affinity(threads[changes % threadCount], mask,
				sizeof(mask)) != B_OK) {
			errors++;
		}
		changes++;
	}

	// every thread must still get somewhere, on the CPU it has now
	int64 before[kMaxThreads];
	for (int32 i = 0; i < threadCount; i++)
		before[i] = atomic_get64(&sRounds[i]);
	snooze(1000000);
	int32 stuck = 0;
	for (int32 i = 0; i < threadCount; i++) {
		if (atomic_get64(&sRounds[i]) == before[i])
			stuck++;
	}

	sStop = true;
	for (int32 i = 0; i < threadCount; i++) {
		status_t result;
		if (wait_for_thread(threads[i], &result) != B_OK || result != B_OK)
			errors++;
	}

	if (errors != 0 || stuck != 0) {
		printf("FAIL: %" B_PRId32 " errors, %" B_PRId32 " of %" B_PRId32
			" threads made no progress in the last second\n", errors, stuck,
			threadCount);
		return 1;
	}

	printf("PASS: %" B_PRId64 " affinity changes of %" B_PRId32
		" threads on %" B_PRId32 " CPUs in %d s\n", changes, threadCount,
		cpus, seconds);
	return 0;
}

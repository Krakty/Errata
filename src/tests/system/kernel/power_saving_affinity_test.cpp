/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	power_saving_affinity_test [seconds | --mode <low-latency|power-saving>]:
	starts threads with a CPU mask in the power saving scheduler mode while
	all CPUs are busy.

	In that mode a new thread goes to the core that collects the small
	tasks, or else to one with little load, or else to an idle core of the
	package that is in use most, or else to the least loaded one of the
	busy cores. With no idle core left there is none to return at the third
	step, and for a thread with a CPU mask the kernel looked at the CPUs
	of that missing core: a NULL pointer dereference in choose_core()
	(power_saving.cpp),

	  PANIC: page fault, but interrupts were disabled

	whenever a thread with a mask was placed while every core of its mask
	had a high load and no core was idle. Suspend to idle switches to this
	mode, and so does the user (Deskbar, ProcessController).

	Here two threads per CPU, bound to it by their masks, keep every CPU
	busy (left alone, this mode packs them onto as few cores as it can and
	leaves the others idle). Meanwhile, for the given number of seconds
	(default 10), the main thread starts short threads, each with a mask of
	one CPU (all CPUs in turn), and waits for them. Each must have run on
	its CPU only. In the second half of the time one thread per CPU works
	for 0.9 ms and sleeps for 0.1 ms instead: the cores still count as
	loaded, but each is idle for a moment a thousand times per second, so
	that the list of idle cores changes while new threads are placed.

	The compilers in use (gcc 13 for x86_64 and for the x86 kernel) happen
	to drop the dereference when there is no idle core at all, as its
	result does not matter then; what is left of the defect in their code
	is the case of the last idle core being taken between the two looks at
	the list, which this test may or may not hit.

	With --mode the program only switches the scheduler mode and exits, to
	run other tests in power saving mode. Otherwise it puts back the mode
	it found.

	Must run as root. Prints PASS, FAIL or SKIPPED (one CPU) and exits with
	status 0, 1 or 2. A kernel without the fix does not get to print
	anything.
*/


#include <OS.h>
#include <scheduler.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


extern "C" int _kern_get_cpu();
extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxCPUs = 256;

static volatile bool sStop;
static volatile bool sFlicker;


static status_t
hog(void* cookie)
{
	const bool first = cookie != NULL;
	volatile uint64 x = 1;
	while (!sStop) {
		if (!sFlicker) {
			x = x * 6364136223846793005ULL + 1;
			continue;
		}

		// the first thread of each CPU leaves it idle now and then, the
		// second one for good
		if (!first) {
			snooze(10000);
			continue;
		}
		const bigtime_t end = system_time() + 900;
		while (system_time() < end)
			x = x * 6364136223846793005ULL + 1;
		snooze(100);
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


/*!	Returns how many times it found itself on another CPU than the one
	given.
*/
static status_t
masked(void* cookie)
{
	const int32 expected = (int32)(addr_t)cookie;
	int32 elsewhere = 0;
	for (int32 i = 0; i < 20; i++) {
		if (_kern_get_cpu() != expected)
			elsewhere++;
		volatile uint64 x = 1;
		for (int32 k = 0; k < 2000; k++)
			x = x * 6364136223846793005ULL + 1;
	}
	return elsewhere;
}


int
main(int argc, char** argv)
{
	if (argc > 2 && strcmp(argv[1], "--mode") == 0) {
		const int32 mode = strcmp(argv[2], "power-saving") == 0
			? SCHEDULER_MODE_POWER_SAVING : SCHEDULER_MODE_LOW_LATENCY;
		status_t status = set_scheduler_mode(mode);
		printf("scheduler mode %d: %s\n", (int)get_scheduler_mode(),
			strerror(status));
		return status == B_OK ? 0 : 1;
	}

	const int32 seconds = argc > 1 ? atoi(argv[1]) : 10;

	system_info info;
	get_system_info(&info);
	int32 cpuCount = info.cpu_count;
	if (cpuCount > kMaxCPUs)
		cpuCount = kMaxCPUs;
	if (cpuCount < 2) {
		printf("SKIPPED: needs two CPUs\n");
		return 2;
	}

	const int32 oldMode = get_scheduler_mode();
	status_t status = set_scheduler_mode(SCHEDULER_MODE_POWER_SAVING);
	if (status != B_OK
		|| get_scheduler_mode() != SCHEDULER_MODE_POWER_SAVING) {
		printf("FAIL: can't switch to power saving mode: %s\n",
			strerror(status));
		return 1;
	}

	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);

	const int32 hogCount = 2 * cpuCount;
	thread_id* hogs = new thread_id[hogCount];
	for (int32 i = 0; i < hogCount; i++) {
		hogs[i] = spawn_thread(hog, "hog", B_NORMAL_PRIORITY,
			(void*)(addr_t)(i < cpuCount ? 1 : 0));
		if (hogs[i] < 0 || set_mask(hogs[i], i % cpuCount) != B_OK
			|| resume_thread(hogs[i]) != B_OK) {
			printf("FAIL: can't start a thread\n");
			set_scheduler_mode(oldMode);
			return 1;
		}
	}
	// until the cores count as loaded
	snooze(2000000);

	int64 started = 0;
	int64 elsewhere = 0;
	int32 errors = 0;
	const bigtime_t start = system_time();
	const bigtime_t end = start + seconds * 1000000LL;
	while (system_time() < end && errors == 0) {
		if (system_time() - start >= (end - start) / 2)
			sFlicker = true;

		const int32 cpu = started % cpuCount;
		thread_id thread = spawn_thread(masked, "masked",
			B_NORMAL_PRIORITY, (void*)(addr_t)cpu);
		status_t result = 0;
		if (thread < 0 || set_mask(thread, cpu) != B_OK
			|| resume_thread(thread) != B_OK
			|| wait_for_thread(thread, &result) != B_OK) {
			errors++;
			break;
		}
		elsewhere += result;
		started++;
	}

	sStop = true;
	for (int32 i = 0; i < hogCount; i++) {
		status_t result;
		wait_for_thread(hogs[i], &result);
	}
	delete[] hogs;
	set_scheduler_mode(oldMode);

	if (errors != 0 || elsewhere != 0 || started < cpuCount) {
		printf("FAIL: %lld threads with a mask of one CPU started on %d "
			"busy CPUs in power saving mode: %d errors, %lld times a "
			"thread ran on a CPU that is not in its mask\n",
			(long long)started, (int)cpuCount, (int)errors,
			(long long)elsewhere);
		return 1;
	}

	printf("PASS: %lld threads with a mask of one CPU started on %d busy "
		"CPUs in power saving mode in %d s, each ran on its CPU only\n",
		(long long)started, (int)cpuCount, (int)seconds);
	return 0;
}

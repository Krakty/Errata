/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Starts and stops the system profiler (what `profile -a` does) many times,
	sampling with a short interval on all CPUs.

	Stopping it deleted the profiler right after asking all CPUs to cancel
	their sampling timers, without waiting for them to do so. A timer that
	fired on another CPU meanwhile wrote a sample into the freed buffer and
	re-armed itself: "PANIC: page fault, but interrupts were disabled" in
	SystemProfiler::_AllocateBuffer() from _ProfilingEvent() and
	timer_interrupt(), on an idle CPU of a 48 CPU guest. The more CPUs, the
	likelier.

	Half of the CPUs are kept busy, the other half idle. A kernel with the
	bug panics; the test then fails by not finishing. Prints PASS or FAIL,
	exits 0 on PASS. Needs root, like `profile -a`.

	Usage: system_profiler_stop_test [rounds]
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include <syscalls.h>
#include <system_profiler_defs.h>


static const int32 kDefaultRounds = 2000;
static const size_t kBufferSize = 1024 * 1024;
static const bigtime_t kInterval = 10;
	// the shortest allowed (B_DEBUG_MIN_PROFILE_INTERVAL)

static volatile bool sQuit;


static status_t
spin_thread(void*)
{
	volatile uint32 counter = 0;
	while (!sQuit)
		counter++;
	return B_OK;
}


int
main(int argc, char** argv)
{
	int32 rounds = argc > 1 ? atoi(argv[1]) : kDefaultRounds;

	system_info info;
	get_system_info(&info);
	int32 spinnerCount = info.cpu_count / 2;
	if (spinnerCount > 64)
		spinnerCount = 64;
	thread_id spinners[64];
	for (int32 i = 0; i < spinnerCount; i++) {
		spinners[i] = spawn_thread(spin_thread, "spinner", B_LOW_PRIORITY,
			NULL);
		resume_thread(spinners[i]);
	}

	int failures = 0;
	for (int32 round = 0; round < rounds; round++) {
		void* address;
		area_id area = create_area("profiling buffer", &address,
			B_ANY_ADDRESS, kBufferSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			printf("FAIL: create_area: %s\n", strerror(area));
			failures++;
			break;
		}

		system_profiler_parameters parameters;
		memset(&parameters, 0, sizeof(parameters));
		parameters.buffer_area = area;
		parameters.flags = B_SYSTEM_PROFILER_SAMPLING_EVENTS;
			// the team, thread and image events only add to the start time
		parameters.interval = kInterval;
		parameters.stack_depth = 16;
		parameters.profile_kernel = true;

		status_t error = _kern_system_profiler_start(&parameters);
		if (error != B_OK) {
			printf("FAIL: round %" B_PRId32 ": start: %s\n", round,
				strerror(error));
			failures++;
			delete_area(area);
			break;
		}

		// Let the timers run for a varying while, sometimes not at all, so
		// that they fire at all kinds of moments while stopping.
		bigtime_t delay = (round % 7) * 150;
		if (delay > 0)
			snooze(delay);

		error = _kern_system_profiler_stop();
		if (error != B_OK) {
			printf("FAIL: round %" B_PRId32 ": stop: %s\n", round,
				strerror(error));
			failures++;
		}
		delete_area(area);

		if (failures > 0)
			break;
	}

	sQuit = true;
	for (int32 i = 0; i < spinnerCount; i++) {
		status_t result;
		wait_for_thread(spinners[i], &result);
	}

	if (failures > 0)
		return 1;

	printf("PASS: started and stopped the system profiler %" B_PRId32
		" times on %" B_PRIu32 " CPUs\n", rounds, info.cpu_count);
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Disables and enables CPUs in a loop while the system is under load
	(ticket #18430). Worker threads spin, block on a semaphore and wake each
	other, and short-lived threads and teams come and go, so that threads
	are queued, running and exiting on the CPUs being disabled.

	The worker threads page fault now and then (they touch new memory),
	which pins them to their CPU while they hold its translation map locked:
	a CPU that was disabled meanwhile must still run them.

	Usage: cpu_disable_stress_test [seconds [workers]]
	Must run as root. Leaves all CPUs enabled.

	Run it with one CPU per core and with several (hyper-threading; in QEMU
	"-smp 8,sockets=1,cores=4,threads=2"): disabling a CPU while the caller
	ran on another CPU of the same core used to end in a panic at once
	("ASSERT FAILED ... smp_get_current_cpu() == cpuID").
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


extern "C" status_t _kern_set_cpu_enabled(int32 cpu, bool enabled);


static volatile bool sStop;
static sem_id sSemaphore;
static int32 sToggles;
static int32 sToggleFailures;
static int32 sSpawns;
static int32 sForks;


static status_t
worker(void* data)
{
	uint32 state = (uint32)(addr_t)data;
	while (!sStop) {
		state = state * 1103515245 + 12345;
		switch ((state >> 16) % 4) {
			case 0:
			{
				// spin for a while
				bigtime_t end = system_time() + 200 + (state >> 20) % 2000;
				while (system_time() < end)
					;
				break;
			}
			case 1:
				acquire_sem_etc(sSemaphore, 1, B_RELATIVE_TIMEOUT,
					(state >> 20) % 3000);
				break;
			case 2:
				release_sem_etc(sSemaphore, 2, B_DO_NOT_RESCHEDULE);
				break;
			case 3:
			{
				// fault in fresh memory, which pins the thread to its CPU
				// while it maps the page
				const size_t size = 16 * B_PAGE_SIZE;
				uint8* memory = (uint8*)mmap(NULL, size,
					PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (memory != MAP_FAILED) {
					for (size_t offset = 0; offset < size;
							offset += B_PAGE_SIZE) {
						memory[offset] = 1;
					}
					munmap(memory, size);
				}
				snooze((state >> 20) % 500);
				break;
			}
		}
	}
	return B_OK;
}


static status_t
short_thread(void*)
{
	bigtime_t end = system_time() + 100;
	while (system_time() < end)
		;
	return B_OK;
}


static status_t
spawner(void*)
{
	while (!sStop) {
		thread_id thread = spawn_thread(short_thread, "short",
			B_NORMAL_PRIORITY, NULL);
		if (thread >= 0) {
			resume_thread(thread);
			status_t result;
			wait_for_thread(thread, &result);
			atomic_add(&sSpawns, 1);
		}
	}
	return B_OK;
}


static status_t
forker(void*)
{
	while (!sStop) {
		pid_t child = fork();
		if (child == 0) {
			bigtime_t end = system_time() + 500;
			while (system_time() < end)
				;
			_exit(0);
		}
		if (child > 0) {
			int status;
			waitpid(child, &status, 0);
			atomic_add(&sForks, 1);
		} else
			snooze(1000);
	}
	return B_OK;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 60;
	int workers = argc > 2 ? atoi(argv[2]) : 16;
	if (workers < 1 || workers > 128)
		workers = 16;

	system_info info;
	get_system_info(&info);
	if (info.cpu_count < 2) {
		printf("SKIP: needs at least 2 CPUs\n");
		return 0;
	}

	sSemaphore = create_sem(0, "cpu disable stress");

	thread_id threads[128 + 2];
	int count = 0;
	for (int i = 0; i < workers; i++) {
		// Low and normal priorities only: with all but one CPU disabled,
		// higher priority spinners would starve the test's own main thread
		// (and everything else).
		threads[count] = spawn_thread(worker, "worker",
			B_LOW_PRIORITY + i % 2 * 5, (void*)(addr_t)(i * 7919 + 1));
		resume_thread(threads[count++]);
	}
	threads[count] = spawn_thread(spawner, "spawner", B_NORMAL_PRIORITY,
		NULL);
	resume_thread(threads[count++]);
	threads[count] = spawn_thread(forker, "forker", B_NORMAL_PRIORITY, NULL);
	resume_thread(threads[count++]);

	printf("cpu_disable_stress_test: %" B_PRIu32 " CPUs, %d workers, %d s\n",
		info.cpu_count, workers, seconds);
	fflush(stdout);

	// Toggle every CPU but CPU 0 in turn, as the ticket's test program
	// toggles CPU 1, and now and then several at once.
	bigtime_t end = system_time() + (bigtime_t)seconds * 1000000;
	uint32 state = 1;
	while (system_time() < end) {
		state = state * 1103515245 + 12345;
		int32 cpu = 1 + (state >> 16) % (info.cpu_count - 1);
		bool enabled = (state >> 24) % 2 != 0;
		if (_kern_set_cpu_enabled(cpu, enabled) == B_OK)
			atomic_add(&sToggles, 1);
		else
			atomic_add(&sToggleFailures, 1);
	}

	for (int32 cpu = 0; cpu < (int32)info.cpu_count; cpu++)
		_kern_set_cpu_enabled(cpu, true);

	sStop = true;
	release_sem_etc(sSemaphore, workers * 2, 0);
	for (int i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}
	delete_sem(sSemaphore);

	get_system_info(&info);
	printf("PASS: %" B_PRId32 " toggles (%" B_PRId32 " refused), %" B_PRId32
		" threads, %" B_PRId32 " forks, no panic\n", sToggles,
		sToggleFailures, sSpawns, sForks);
	return 0;
}

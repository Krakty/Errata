/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	stop_report_continued_test [rounds]: what waitpid() tells the parent of a
	multi-threaded child about stops and continues has to agree with what the
	child does.

	The child runs four threads besides its main thread; all count in shared
	memory. It is run three times: with the default action for SIGCONT, with
	a handler for it, and with SIGCONT ignored.

	Part 1: SIGSTOP; the stop has to be reported. Then SIGCONT; the child has
	to run and waitpid(WCONTINUED) has to report it.

	Part 2: SIGSTOP and SIGCONT with a pause of 0 to 2 ms in between. After
	that the child has to run, and the last thing reported, if anything was,
	must not be the stop.

	Prints the number of rounds that failed for each; exits 1 if any did.
*/


#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const int kThreads = 4;

static volatile uint64_t* sCounters;
	// one per thread, [0] is the main thread's


static uint64_t
main_counter(void)
{
	return sCounters[0];
}


static int
main_thread_moves(bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	uint64_t before = main_counter();
	while (system_time() < end) {
		if (main_counter() != before)
			return 1;
		snooze(1000);
	}
	return main_counter() != before;
}


/*!	Fetches one report about the child without waiting: 's' stopped,
	'c' continued, 0 none. waitid() is used, as a status of waitpid() for a
	continued child also satisfies WIFSTOPPED().
*/
static int
next_report(pid_t child)
{
	siginfo_t info;
	memset(&info, 0, sizeof(info));
	if (waitid(P_PID, child, &info, WSTOPPED | WCONTINUED | WNOHANG) != 0
		|| info.si_pid != child) {
		return 0;
	}
	if (info.si_code == CLD_STOPPED)
		return 's';
	if (info.si_code == CLD_CONTINUED)
		return 'c';
	return 0;
}


/*!	Waits up to \a timeout microseconds for a report of the given kind
	('s' stopped, 'c' continued). Other reports are dropped.
*/
static int
wait_report(pid_t child, int kind, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	do {
		int report = next_report(child);
		if (report == kind)
			return 1;
		if (report != 0)
			continue;
		snooze(1000);
	} while (system_time() < end);
	return 0;
}


/*!	Collects the reports of the child for \a time microseconds and returns
	the last one: 's' stopped, 'c' continued, 0 none.
*/
static int
last_report(pid_t child, bigtime_t time)
{
	bigtime_t end = system_time() + time;
	int last = 0;
	do {
		int report = next_report(child);
		if (report != 0) {
			last = report;
			continue;
		}
		snooze(2000);
	} while (system_time() < end);
	return last;
}


static void
continue_handler(int signal)
{
}


static void*
thread_main(void* data)
{
	volatile uint64_t* counter = (volatile uint64_t*)data;
	for (;;)
		(*counter)++;
	return NULL;
}


static void
child_main(int mode)
{
	int i;

	if (mode == 1)
		signal(SIGCONT, continue_handler);
	else if (mode == 2)
		signal(SIGCONT, SIG_IGN);

	for (i = 1; i <= kThreads; i++) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, thread_main,
				(void*)&sCounters[i]) != 0) {
			_exit(1);
		}
	}
	for (;;)
		sCounters[0]++;
}


static int
run(int mode, const char* name, int rounds)
{
	int noStopReport = 0;
	int noContinueReport = 0;
	int notRunning = 0;
	int stoppedButRuns = 0;
	int raceNotRunning = 0;
	int status;
	int i;
	pid_t child;

	memset((void*)sCounters, 0, sizeof(uint64_t) * (kThreads + 1));
	child = fork();
	if (child < 0) {
		printf("fork failed: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0) {
		child_main(mode);
		_exit(0);
	}

	// wait until all threads count
	for (i = 0; i <= kThreads; i++) {
		bigtime_t end = system_time() + 5000000;
		while (sCounters[i] == 0 && system_time() < end)
			snooze(1000);
		if (sCounters[i] == 0) {
			printf("%s: thread %d of the child does not run\n", name, i);
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
			return 1;
		}
	}

	// part 1
	for (i = 0; i < rounds; i++) {
		kill(child, SIGSTOP);
		if (!wait_report(child, 's', 2000000))
			noStopReport++;

		kill(child, SIGCONT);
		if (!main_thread_moves(2000000))
			notRunning++;
		if (!wait_report(child, 'c', 500000))
			noContinueReport++;
	}
	printf("%s: stop, continue: %d of %d stops not reported, %d continues not "
		"reported, %d times not running after\n", name, noStopReport, rounds,
		noContinueReport, notRunning);

	// part 2
	last_report(child, 20000);
	for (i = 0; i < rounds; i++) {
		bigtime_t until;
		int last;

		kill(child, SIGSTOP);
		until = system_time() + (i * 37) % 2000;
		while (system_time() < until)
			;
		kill(child, SIGCONT);

		last = last_report(child, 40000);
		if (!main_thread_moves(1000000)) {
			raceNotRunning++;
			kill(child, SIGCONT);
			main_thread_moves(2000000);
			last_report(child, 20000);
		} else if (last == 's')
			stoppedButRuns++;
	}
	printf("%s: stop and continue at once: %d of %d times reported as stopped "
		"while running, %d times not running\n", name, stoppedButRuns, rounds,
		raceNotRunning);

	kill(child, SIGKILL);
	waitpid(child, &status, 0);

	return noStopReport + noContinueReport + notRunning + stoppedButRuns
		+ raceNotRunning > 0;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	int failed = 0;

	sCounters = (volatile uint64_t*)mmap(NULL, B_PAGE_SIZE,
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sCounters == MAP_FAILED) {
		printf("mmap failed: %s\n", strerror(errno));
		return 1;
	}

	failed += run(0, "default action", rounds);
	failed += run(1, "handler", rounds);
	failed += run(2, "ignored", rounds);

	if (failed > 0) {
		printf("FAILED\n");
		return 1;
	}
	printf("PASSED\n");
	return 0;
}

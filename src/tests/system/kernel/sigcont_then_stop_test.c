/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	sigcont_then_stop_test [rounds]: of a SIGCONT and a stop signal sent one
	right after the other, the later one decides.

	Part 1: the child counts in shared memory. The parent sends SIGCONT and
	SIGSTOP without a pause; the child has to be reported as stopped and must
	stand still. SIGCONT continues it for the next round.

	Part 2: the other order, SIGSTOP and then SIGCONT at once: the child has
	to run.

	Part 3: resume_thread() and suspend_thread() at once on a counting thread
	of this team: it has to be suspended; resume_thread() resumes it.

	Prints one line per part with the number of rounds that failed; exits 1 if
	any did.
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


static volatile uint64_t* sCounter;
static volatile int sQuit;


static int
counter_stands(bigtime_t time)
{
	uint64_t before = *sCounter;
	snooze(time);
	return *sCounter == before;
}


static int
counter_moves(bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	uint64_t before = *sCounter;
	while (system_time() < end) {
		if (*sCounter != before)
			return 1;
		snooze(1000);
	}
	return *sCounter != before;
}


/*!	Waits up to \a timeout microseconds until the counter stands still for
	20 ms.
*/
static int
counter_stops(bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	do {
		if (counter_stands(20000))
			return 1;
	} while (system_time() < end);
	return 0;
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


static void*
thread_main(void* data)
{
	*sCounter = 1;
	while (!sQuit)
		(*sCounter)++;
	return NULL;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 200;
	int lostStops = 0;
	int notReported = 0;
	int notContinued = 0;
	int lostContinues = 0;
	int lostSuspends = 0;
	int notResumed = 0;
	int status;
	int i;
	pid_t child;
	pthread_t thread;
	thread_id id;

	sCounter = (volatile uint64_t*)mmap(NULL, B_PAGE_SIZE,
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sCounter == MAP_FAILED) {
		printf("mmap failed: %s\n", strerror(errno));
		return 1;
	}

	*sCounter = 0;
	child = fork();
	if (child < 0) {
		printf("fork failed: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0) {
		for (;;)
			(*sCounter)++;
	}
	if (!counter_moves(5000000)) {
		printf("the child does not run\n");
		return 1;
	}

	// part 1: SIGCONT, then SIGSTOP
	for (i = 0; i < rounds; i++) {
		kill(child, SIGCONT);
		kill(child, SIGSTOP);

		if (!counter_stops(1000000))
			lostStops++;
		else if (last_report(child, 50000) != 's')
			notReported++;

		kill(child, SIGCONT);
		if (!counter_moves(2000000))
			notContinued++;
		last_report(child, 5000);
			// drop the reports of this round
	}
	printf("SIGCONT then SIGSTOP: %d of %d stops lost, %d not reported, %d "
		"not continued after\n", lostStops, rounds, notReported, notContinued);

	// part 2: SIGSTOP, then SIGCONT
	for (i = 0; i < rounds; i++) {
		kill(child, SIGSTOP);
		kill(child, SIGCONT);

		snooze(20000);
		if (!counter_moves(500000)) {
			lostContinues++;
			kill(child, SIGCONT);
			counter_moves(2000000);
		}
	}
	printf("SIGSTOP then SIGCONT: %d of %d continues lost\n", lostContinues,
		rounds);

	kill(child, SIGKILL);
	waitpid(child, &status, 0);

	// part 3: resume_thread(), then suspend_thread()
	*sCounter = 0;
	if (pthread_create(&thread, NULL, thread_main, NULL) != 0) {
		printf("pthread_create failed\n");
		return 1;
	}
	id = get_pthread_thread_id(thread);
	if (!counter_moves(5000000)) {
		printf("the thread does not run\n");
		return 1;
	}

	for (i = 0; i < rounds; i++) {
		resume_thread(id);
		suspend_thread(id);

		if (!counter_stops(1000000))
			lostSuspends++;

		resume_thread(id);
		if (!counter_moves(2000000))
			notResumed++;
	}
	printf("resume_thread() then suspend_thread(): %d of %d suspends lost, %d "
		"not resumed after\n", lostSuspends, rounds, notResumed);

	sQuit = 1;
	resume_thread(id);
	pthread_join(thread, NULL);

	if (lostStops + notReported + notContinued + lostContinues + lostSuspends
			+ notResumed > 0) {
		printf("FAILED\n");
		return 1;
	}
	printf("PASSED\n");
	return 0;
}

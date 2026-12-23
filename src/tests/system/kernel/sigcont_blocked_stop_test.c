/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	sigcont_blocked_stop_test [rounds]: a SIGCONT that is pending because the
	target blocks it must not keep the target from being stopped.

	Part 1, a process: the child blocks SIGCONT and counts in shared memory.
	The parent sends it SIGCONT (which stays pending), then SIGSTOP. The child
	has to be reported as stopped and must not count any more; SIGCONT then
	makes it count again.

	Part 2, a thread: the same with pthread_kill(SIGCONT) and
	suspend_thread() on a thread of this team, resume_thread() after it.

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


/*!	Returns whether the counter stands still for \a time microseconds. */
static int
counter_stands(bigtime_t time)
{
	uint64_t before = *sCounter;
	snooze(time);
	return *sCounter == before;
}


/*!	Waits up to \a timeout microseconds for the counter to move. */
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


/*!	Waits up to \a timeout microseconds for the child to be reported as
	stopped.
*/
static int
wait_stopped(pid_t child, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	do {
		int status;
		pid_t result = waitpid(child, &status, WUNTRACED | WNOHANG);
		if (result == child)
			return WIFSTOPPED(status);
		snooze(2000);
	} while (system_time() < end);
	return 0;
}


static void
child_main(void)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCONT);
	sigprocmask(SIG_BLOCK, &set, NULL);
	*sCounter = 1;
	for (;;)
		(*sCounter)++;
}


static int
process_round(int round)
{
	int failed = 0;
	int status;
	pid_t child;

	*sCounter = 0;
	child = fork();
	if (child < 0) {
		printf("fork failed: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0) {
		child_main();
		_exit(0);
	}

	if (!counter_moves(5000000)) {
		printf("process round %d: the child does not run\n", round);
		failed = 1;
	}

	kill(child, SIGCONT);
	snooze(20000);
		// the child blocks it; it is pending now
	kill(child, SIGSTOP);

	if (!wait_stopped(child, 2000000)) {
		if (!failed)
			printf("process round %d: not reported as stopped\n", round);
		failed = 1;
	}
	if (!counter_stands(100000)) {
		if (!failed)
			printf("process round %d: the child runs on\n", round);
		failed = 1;
	}

	if (!failed) {
		kill(child, SIGCONT);
		if (!counter_moves(2000000)) {
			printf("process round %d: SIGCONT does not continue the child\n",
				round);
			failed = 1;
		}
	}

	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	return failed;
}


static void*
thread_main(void* data)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCONT);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	*sCounter = 1;
	while (!sQuit)
		(*sCounter)++;
	return NULL;
}


static int
thread_round(int round)
{
	int failed = 0;
	pthread_t thread;
	thread_id id;

	*sCounter = 0;
	sQuit = 0;
	if (pthread_create(&thread, NULL, thread_main, NULL) != 0) {
		printf("pthread_create failed\n");
		return 1;
	}
	id = get_pthread_thread_id(thread);

	if (!counter_moves(5000000)) {
		printf("thread round %d: the thread does not run\n", round);
		failed = 1;
	}

	pthread_kill(thread, SIGCONT);
	snooze(20000);
	suspend_thread(id);
	snooze(50000);
		// time to get there

	if (!counter_stands(100000)) {
		if (!failed)
			printf("thread round %d: the thread runs on\n", round);
		failed = 1;
	}

	resume_thread(id);
	if (!counter_moves(2000000)) {
		if (!failed) {
			printf("thread round %d: resume_thread() does not resume it\n",
				round);
		}
		failed = 1;
	}

	sQuit = 1;
	pthread_join(thread, NULL);
	return failed;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 20;
	int processFailed = 0;
	int threadFailed = 0;
	int i;

	sCounter = (volatile uint64_t*)mmap(NULL, B_PAGE_SIZE,
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sCounter == MAP_FAILED) {
		printf("mmap failed: %s\n", strerror(errno));
		return 1;
	}

	for (i = 0; i < rounds; i++)
		processFailed += process_round(i);
	printf("process: SIGCONT blocked and pending, then SIGSTOP: %d of %d "
		"rounds failed\n", processFailed, rounds);

	for (i = 0; i < rounds; i++)
		threadFailed += thread_round(i);
	printf("thread: SIGCONT blocked and pending, then suspend_thread(): %d of "
		"%d rounds failed\n", threadFailed, rounds);

	if (processFailed + threadFailed > 0) {
		printf("FAILED\n");
		return 1;
	}
	printf("PASSED\n");
	return 0;
}

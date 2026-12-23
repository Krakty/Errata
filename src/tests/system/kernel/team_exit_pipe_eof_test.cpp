/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	A team that has exited must not keep its file descriptors open.

	_kern_get_cpuclockid() (clock_getcpuclockid(), pthread_getcpuclockid())
	acquired a reference to the team or thread it was asked about and never
	released it. The team's FD table is released when the Team object is
	deleted, so a team that had once been the subject of
	clock_getcpuclockid() kept all its descriptors open after it was gone:
	"./pthread_clock_test | head" never saw the end of the pipe.

	Each case forks a child that holds the write end of a pipe, does one
	thing and exits. The parent then must read end-of-file from the pipe
	before a deadline. The cases besides the clock ID ones exit while another
	thread is blocked in read(), poll(), a condition wait or snooze(), which
	are the other ways a thread could outlive the release of the FD table.

	Prints one PASS or FAIL line per case; the exit status is 0 when all of
	them passed.
*/


#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>


static const int kDeadlineSeconds = 30;

static int sFailures = 0;
static int sBlockPipe[2];
static pthread_mutex_t sMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sCondition = PTHREAD_COND_INITIALIZER;


static void*
read_thread(void*)
{
	char buffer[1];
	read(sBlockPipe[0], buffer, 1);
	return NULL;
}


static void*
poll_thread(void*)
{
	struct pollfd pollFD = { sBlockPipe[0], POLLIN, 0 };
	poll(&pollFD, 1, -1);
	return NULL;
}


static void*
condition_thread(void*)
{
	pthread_mutex_lock(&sMutex);
	while (true)
		pthread_cond_wait(&sCondition, &sMutex);
	return NULL;
}


static void*
snooze_thread(void*)
{
	snooze(3600 * 1000000LL);
	return NULL;
}


static void
start_blocked_thread(void* (*function)(void*))
{
	if (pipe(sBlockPipe) != 0)
		_exit(10);
	pthread_t thread;
	if (pthread_create(&thread, NULL, function, NULL) != 0)
		_exit(11);
	// let it block
	snooze(100000);
}


static void
own_team_clock()
{
	clockid_t clock;
	if (clock_getcpuclockid(getpid(), &clock) != 0)
		_exit(12);
}


static void
own_team_clock_by_zero()
{
	clockid_t clock;
	if (clock_getcpuclockid(0, &clock) != 0)
		_exit(12);
}


static void
thread_clock()
{
	clockid_t clock;
	if (pthread_getcpuclockid(pthread_self(), &clock) != 0)
		_exit(13);
}


static void
other_thread_clock()
{
	start_blocked_thread(snooze_thread);
	pthread_t thread;
	if (pthread_create(&thread, NULL, snooze_thread, NULL) != 0)
		_exit(11);
	clockid_t clock;
	if (pthread_getcpuclockid(thread, &clock) != 0)
		_exit(13);
}


static void
blocked_in_read()
{
	start_blocked_thread(read_thread);
}


static void
blocked_in_poll()
{
	start_blocked_thread(poll_thread);
}


static void
blocked_in_condition_wait()
{
	start_blocked_thread(condition_thread);
}


static void
blocked_in_snooze()
{
	start_blocked_thread(snooze_thread);
}


static void
nothing()
{
}


/*!	Forks a child that keeps the write end of a pipe, calls \a function and
	exits. If \a parentAsksForClock, the parent asks for the child's CPU clock
	ID while the child is alive. Then the pipe must report end-of-file.
*/
static void
run_case(const char* name, void (*function)(), bool parentAsksForClock,
	bool exitFromMain)
{
	int fds[2];
	int ready[2];
	if (pipe(fds) != 0 || pipe(ready) != 0) {
		printf("FAIL: %s: pipe: %s\n", name, strerror(errno));
		sFailures++;
		return;
	}

	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: %s: fork: %s\n", name, strerror(errno));
		sFailures++;
		return;
	}
	if (child == 0) {
		close(fds[0]);
		close(ready[1]);
		function();
		// wait until the parent has done its part
		char buffer[1];
		read(ready[0], buffer, 1);
		if (exitFromMain)
			exit(0);
		_exit(0);
	}
	close(fds[1]);
	close(ready[0]);

	bool failed = false;
	if (parentAsksForClock) {
		clockid_t clock;
		int error = clock_getcpuclockid(child, &clock);
		if (error != 0) {
			printf("FAIL: %s: clock_getcpuclockid(): %s\n", name,
				strerror(error));
			failed = true;
		}
	}
	close(ready[1]);

	int status = 0;
	bool exited = false;
	for (int i = 0; i < kDeadlineSeconds * 100; i++) {
		pid_t result = waitpid(child, &status, WNOHANG);
		if (result == child) {
			exited = true;
			break;
		}
		usleep(10000);
	}
	if (!exited) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		printf("FAIL: %s: the child did not exit in %d s\n", name,
			kDeadlineSeconds);
		failed = true;
	} else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL: %s: child status %#x\n", name, status);
		failed = true;
	}

	if (!failed) {
		// The child is gone and reaped: its write end must be closed.
		struct pollfd pollFD = { fds[0], POLLIN, 0 };
		int polled = poll(&pollFD, 1, kDeadlineSeconds * 1000);
		char buffer[1];
		if (polled == 0) {
			printf("FAIL: %s: no end-of-file %d s after the child was "
				"reaped: its write end of the pipe is still open\n", name,
				kDeadlineSeconds);
			failed = true;
		} else if (polled < 0 || read(fds[0], buffer, 1) != 0) {
			printf("FAIL: %s: poll/read: %s\n", name, strerror(errno));
			failed = true;
		}
	}
	close(fds[0]);

	if (failed)
		sFailures++;
	else
		printf("PASS: %s\n", name);
	fflush(stdout);
}


int
main()
{
	run_case("plain exit", nothing, false, true);
	run_case("clock_getcpuclockid() of the own team", own_team_clock, false,
		true);
	run_case("clock_getcpuclockid(0)", own_team_clock_by_zero, false, true);
	run_case("clock_getcpuclockid() by another team", nothing, true, true);
	run_case("pthread_getcpuclockid() of the main thread", thread_clock,
		false, true);
	run_case("pthread_getcpuclockid() of another thread", other_thread_clock,
		false, true);
	run_case("exit() with a thread blocked in read()", blocked_in_read, false,
		true);
	run_case("_exit() with a thread blocked in read()", blocked_in_read,
		false, false);
	run_case("exit() with a thread blocked in poll()", blocked_in_poll, false,
		true);
	run_case("exit() with a thread in a condition wait",
		blocked_in_condition_wait, false, true);
	run_case("exit() with a thread in snooze()", blocked_in_snooze, false,
		true);

	printf("%s\n", sFailures == 0 ? "all passed" : "FAILURES");
	return sFailures == 0 ? 0 : 1;
}

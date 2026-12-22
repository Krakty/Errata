/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	A team that forks right after starting its first thread: the child must
	still be able to start threads. The first thread a team starts switches
	the heap to threaded mode through pthread_once(); a fork during that left
	the child's pthread_once() waiting for a thread it does not have.

	The switch happens once per team, so every round runs in a new team (the
	test executes itself with "round").
*/


#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const int kRounds = 50;
static volatile int sRan;


static void*
thread_body(void* data)
{
	sRan = 1;
	return NULL;
}


static int
start_thread(void)
{
	pthread_t thread;
	int error = pthread_create(&thread, NULL, thread_body, NULL);
	if (error != 0)
		return error;
	return pthread_detach(thread);
}


/*!	Starts a thread, forks right away, and starts a thread in the child.
	Returns 0 if the child's thread ran within two seconds.
*/
static int
run_round(void)
{
	pid_t child;
	int status;

	if (start_thread() != 0)
		return 2;

	child = fork();
	if (child < 0)
		return 2;
	if (child == 0) {
		int waited;
		sRan = 0;
		if (start_thread() != 0)
			_exit(2);
		for (waited = 0; waited < 200 && !sRan; waited++)
			usleep(10000);
		_exit(sRan ? 0 : 1);
	}

	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return 2;
	return WEXITSTATUS(status);
}


int
main(int argc, char** argv)
{
	int failures = 0;
	int errors = 0;
	int i;

	if (argc > 1 && strcmp(argv[1], "round") == 0)
		return run_round();

	for (i = 0; i < kRounds; i++) {
		pid_t child = fork();
		int status;
		if (child == 0) {
			execl(argv[0], argv[0], "round", (char*)NULL);
			_exit(2);
		}
		if (child < 0 || waitpid(child, &status, 0) != child
			|| !WIFEXITED(status) || WEXITSTATUS(status) == 2) {
			errors++;
		} else if (WEXITSTATUS(status) != 0)
			failures++;
	}

	printf("%s: the thread a child started right after a fork did not run "
		"in %d of %d rounds (%d errors)\n",
		failures == 0 && errors == 0 ? "PASS" : "FAIL", failures, kRounds,
		errors);
	return failures == 0 && errors == 0 ? 0 : 1;
}

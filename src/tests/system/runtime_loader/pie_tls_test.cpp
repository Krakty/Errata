/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	A position independent executable with thread-local storage. The
	compiler uses the local-exec model for the program's own variables, and
	the initial-exec model for std::call_once()'s __once_callable and
	__once_call in libstdc++.so (R_X86_64_TPOFF64). runtime_loader used to
	refuse the latter ("Troubles relocating: Bad data"); with only that
	fixed, local-exec accesses would go below the thread's TLS slots into
	its stack.

	Each thread must see its own copy of every variable, starting with the
	initial values, also one on a stack of its own (pthread_attr_setstack()),
	and a forked child must see the values of the thread that forked. The
	program prints PASS and exits with status 0.
*/


#include <errno.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static __thread int sCounter = 42;
__thread long gZeroed;
__thread char gBuffer[64] = "initial";
alignas(64) __thread int gAligned[4] = { 1, 2, 3, 4 };

static std::once_flag sOnce;
static int sOnceCount;

static const int kThreadCount = 8;


static bool
check_and_bump(int id)
{
	bool ok = sCounter == 42 && gZeroed == 0 && strcmp(gBuffer, "initial") == 0
		&& gAligned[0] == 1 && gAligned[3] == 4
		&& ((uintptr_t)gAligned & 63) == 0;
	if (!ok) {
		printf("FAIL: thread %d sees %d %ld \"%s\" %d %p\n", id, sCounter,
			gZeroed, gBuffer, gAligned[0], gAligned);
	}

	std::call_once(sOnce, [] { sOnceCount++; });

	for (int i = 0; i < 1000; i++) {
		sCounter++;
		gZeroed += 2;
	}
	snprintf(gBuffer, sizeof(gBuffer), "thread %d", id);
	gAligned[0] = id;
	errno = id;

	for (int i = 0; i < 1000; i++)
		sched_yield();

	char expected[64];
	snprintf(expected, sizeof(expected), "thread %d", id);
	if (sCounter != 1042 || gZeroed != 2000 || strcmp(gBuffer, expected) != 0
		|| gAligned[0] != id || errno != id) {
		printf("FAIL: thread %d: TLS changed under it: %d %ld \"%s\" %d %d\n",
			id, sCounter, gZeroed, gBuffer, gAligned[0], errno);
		ok = false;
	}
	return ok;
}


static void*
thread_func(void* arg)
{
	return (void*)(long)check_and_bump((int)(long)arg + 1);
}


int
main()
{
	pthread_t threads[kThreadCount];
	for (int i = 0; i < kThreadCount; i++) {
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		if (i == 0) {
			// a stack of our own
			static const size_t kStackSize = 256 * 1024;
			void* stack = malloc(kStackSize);
			if (stack == NULL
				|| pthread_attr_setstack(&attr, stack, kStackSize) != 0) {
				printf("FAIL: pthread_attr_setstack\n");
				return 1;
			}
		}
		if (pthread_create(&threads[i], &attr, thread_func, (void*)(long)i)
				!= 0) {
			printf("FAIL: pthread_create\n");
			return 1;
		}
		pthread_attr_destroy(&attr);
	}

	bool ok = check_and_bump(0);

	for (int i = 0; i < kThreadCount; i++) {
		void* result;
		if (pthread_join(threads[i], &result) != 0 || result == NULL)
			ok = false;
	}

	if (sOnceCount != 1) {
		printf("FAIL: call_once ran %d times\n", sOnceCount);
		ok = false;
	}

	// a forked child gets the values of the thread that forked
	pid_t child = fork();
	if (child == 0) {
		bool same = sCounter == 1042 && gZeroed == 2000
			&& strcmp(gBuffer, "thread 0") == 0 && gAligned[0] == 0;
		sCounter = 1;
		_exit(same ? 0 : 1);
	}
	int status;
	if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)
		|| WEXITSTATUS(status) != 0) {
		printf("FAIL: forked child did not see the parent's TLS\n");
		ok = false;
	} else if (sCounter != 1042) {
		printf("FAIL: the child's TLS was shared with the parent\n");
		ok = false;
	}

	if (!ok)
		return 1;
	printf("PASS: PIE TLS in %d threads (one on its own stack), call_once "
		"once, fork\n", kThreadCount + 1);
	return 0;
}

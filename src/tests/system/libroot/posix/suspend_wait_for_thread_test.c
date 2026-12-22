/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * suspend_thread() followed by wait_for_thread() must not hang: Terminal
 * (its PtyReader), Expander, Tracker, ScreenSaverRunner, DHCPClient and
 * WindowScreen stop a thread this way when they quit. wait_for_thread()
 * resumes the thread it waits for if it is suspended, and must also do so
 * when the thread hasn't got around to suspending yet: the stop signal of
 * suspend_thread() is usually still pending, or the thread is on its way to
 * suspend, when wait_for_thread() looks. Before the fix, it only resumed
 * threads that were suspended already, and the thread then suspended for
 * good.
 *
 * Each round starts a thread that is blocked in read() on a pipe, running,
 * or sleeping, suspends it, unblocks it (closes the pipe, sets a flag) and
 * waits for it with a timeout. The waits also mustn't get the thread
 * interrupted where nobody suspended it, which pthread_join_no_eintr_test
 * checks.
 */


#include <OS.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define ROUNDS		300
#define WAIT_TIMEOUT	5000000


enum {
	MODE_READ,
	MODE_RUN,
	MODE_SNOOZE,
	MODE_COUNT
};

static const char* kModeNames[] = { "blocked in read()", "running",
	"in snooze()" };

static int sPipe[2];
static volatile int sStop;


static status_t
target(void* cookie)
{
	int mode = (int)(addr_t)cookie;
	switch (mode) {
		case MODE_READ:
		{
			char buffer[16];
			while (read(sPipe[0], buffer, sizeof(buffer)) > 0)
				;
			break;
		}
		case MODE_RUN:
			while (!sStop)
				;
			break;
		case MODE_SNOOZE:
			while (!sStop)
				snooze(100);
			break;
	}
	return 42;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int rounds = argc > 1 ? atoi(argv[1]) : ROUNDS;
	int failures = 0;

	for (int mode = 0; mode < MODE_COUNT; mode++) {
		int hangs = 0;
		for (int round = 0; round < rounds; round++) {
			if (mode == MODE_READ && pipe(sPipe) != 0) {
				perror("pipe");
				return 1;
			}
			sStop = 0;

			thread_id thread = spawn_thread(target, "target",
				B_NORMAL_PRIORITY, (void*)(addr_t)mode);
			resume_thread(thread);
			// let it get into its loop, most of the time
			if (round % 2 == 0)
				snooze(200);

			suspend_thread(thread);
			if (mode == MODE_READ) {
				close(sPipe[1]);
					// read() returns 0 once the thread runs again
			} else
				sStop = 1;

			status_t returnValue = -1;
			status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
				WAIT_TIMEOUT, &returnValue);
			if (status != B_OK || returnValue != 42) {
				if (hangs++ == 0) {
					printf("FAIL: thread %s: wait_for_thread() returned "
						"%s, thread result %d (round %d)\n", kModeNames[mode],
						strerror(status), (int)returnValue, round);
				}
				// unblock it for good
				resume_thread(thread);
				wait_for_thread(thread, &returnValue);
			}

			if (mode == MODE_READ)
				close(sPipe[0]);
		}
		if (hangs > 0) {
			printf("FAIL: thread %s: %d of %d waits timed out\n",
				kModeNames[mode], hangs, rounds);
			failures++;
		}
	}

	if (failures == 0) {
		printf("PASS: suspend_thread() and wait_for_thread(), %d rounds each "
			"with the thread blocked, running and sleeping\n", rounds);
	}
	return failures == 0 ? 0 : 1;
}

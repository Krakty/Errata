/*
 * SPDX-License-Identifier: MIT
 */


#include <OS.h>

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>


static int32 sFinishing;


static void*
finish(void* data)
{
	atomic_set(&sFinishing, 1);
	return NULL;
}


int
main(void)
{
	for (int i = 0; i < 4000; i++) {
		pthread_t thread;
		atomic_set(&sFinishing, 0);
		if (pthread_create(&thread, NULL, finish, NULL) != 0)
			return 1;

		while (!atomic_get(&sFinishing))
			sched_yield();
		if (i % 2 == 0)
			snooze(5);

		int status = pthread_cancel(thread);
		if (pthread_join(thread, NULL) != 0)
			return 1;
		if (status != 0 && status != ESRCH) {
			fprintf(stderr, "pthread_cancel at round %d returned %s\n",
				i, strerror(status));
			return 1;
		}
	}

	puts("all checks passed");
	return 0;
}

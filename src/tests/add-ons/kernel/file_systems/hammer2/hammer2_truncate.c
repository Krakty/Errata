// SPDX-License-Identifier: MIT
// Exercise truncate and regrowth while an earlier write is in flight.
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


static const int kCycles = 1000;
static pthread_barrier_t sBarrier;
static int sFile;
static char sData[1024 * 1024];


static void*
sync_thread(void* unused)
{
	int i;
	for (i = 0; i < kCycles; i++) {
		pthread_barrier_wait(&sBarrier);
		assert(fsync(sFile) == 0);
		pthread_barrier_wait(&sBarrier);
	}
	return NULL;
}


int
main(void)
{
	pthread_t thread;
	int i;
	size_t j;
	sFile = open("regrow", O_RDWR | O_CREAT | O_EXCL, 0600);
	assert(sFile >= 0);
	assert(pthread_barrier_init(&sBarrier, NULL, 2) == 0);
	assert(pthread_create(&thread, NULL, sync_thread, NULL) == 0);
	for (i = 0; i < kCycles; i++) {
		memset(sData, 0x5a, sizeof(sData));
		assert(pwrite(sFile, sData, sizeof(sData), 0) == sizeof(sData));
		pthread_barrier_wait(&sBarrier);
		usleep(i % 20 * 10);
		assert(ftruncate(sFile, 0x1df4) == 0);
		assert(ftruncate(sFile, sizeof(sData)) == 0);
		pthread_barrier_wait(&sBarrier);
		assert(pread(sFile, sData, sizeof(sData), 0) == sizeof(sData));
		for (j = 0; j < sizeof(sData); j++) {
			if (sData[j] != (j < 0x1df4 ? 0x5a : 0)) {
				fprintf(stderr, "cycle %d mismatch at offset %#zx\n", i, j);
				return 1;
			}
		}
	}
	assert(pthread_join(thread, NULL) == 0);
	assert(pthread_barrier_destroy(&sBarrier) == 0);
	assert(close(sFile) == 0);
	assert(unlink("regrow") == 0);
	puts("1000 concurrent sync and truncate cycles verified");
	return 0;
}

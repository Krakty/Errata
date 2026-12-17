// SPDX-License-Identifier: MIT
// Run in an empty directory on the test volume. Each worker owns one file.
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>


static pthread_barrier_t sStart;
static int sOperations;


static int64_t
now(void)
{
	struct timeval time;
	gettimeofday(&time, NULL);
	return (int64_t)time.tv_sec * 1000000 + time.tv_usec;
}


static void*
worker(void* data)
{
	char path[64];
	snprintf(path, sizeof(path), "sync-%ld", (long)data);
	int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	assert(fd >= 0);
	char buffer[4096];
	memset(buffer, 'f', sizeof(buffer));
	pthread_barrier_wait(&sStart);
	for (int i = 0; i < sOperations; i++) {
		memcpy(buffer, &i, sizeof(i));
		assert(write(fd, buffer, sizeof(buffer)) == sizeof(buffer));
		assert(fsync(fd) == 0);
	}
	assert(close(fd) == 0);
	return NULL;
}


int
main(int argc, char** argv)
{
	if (argc != 3)
		return 2;
	int count = atoi(argv[1]);
	sOperations = atoi(argv[2]);
	if (count < 1 || count > 32 || sOperations <= 0)
		return 2;
	pthread_t threads[32];
	assert(pthread_barrier_init(&sStart, NULL, count + 1) == 0);
	for (long i = 0; i < count; i++)
		assert(pthread_create(&threads[i], NULL, worker, (void*)i) == 0);
	int64_t start = now();
	pthread_barrier_wait(&sStart);
	for (int i = 0; i < count; i++)
		assert(pthread_join(threads[i], NULL) == 0);
	int64_t elapsed = now() - start;
	assert(pthread_barrier_destroy(&sStart) == 0);
	printf("threads %d, operations %d, %.2f us/op, %.2f ops/s\n", count,
		sOperations * count, (double)elapsed / count / sOperations,
		1000000.0 * count * sOperations / elapsed);
	for (int i = 0; i < count; i++) {
		char path[64];
		snprintf(path, sizeof(path), "sync-%d", i);
		int fd = open(path, O_RDONLY);
		assert(fd >= 0);
		for (int j = 0; j < sOperations; j++) {
			char buffer[4096];
			assert(read(fd, buffer, sizeof(buffer)) == sizeof(buffer));
			assert(memcmp(buffer, &j, sizeof(j)) == 0);
		}
		assert(close(fd) == 0);
		assert(unlink(path) == 0);
	}
	return 0;
}

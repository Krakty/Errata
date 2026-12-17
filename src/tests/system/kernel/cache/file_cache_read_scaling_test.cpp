/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Measures how cached pread() scales with the number of threads.

	N threads read B_PAGE_SIZE blocks at random aligned offsets for a fixed
	time, either all from one file ("shared"), or each from its own file
	("separate", a control without any shared cache), and the program prints
	the total number of reads per second. Files are created and read once
	before the measurement, so that the reads are served from the file cache.
	A device such as /dev/zero can be given instead of a file; it is then
	read at offset 0 only.

	Usage: file_cache_read_scaling_test [-t threads] [-s seconds]
		[-m shared|separate] [-S file size in MiB] [-b block size] [-q] [-k]
		[-W] path

	-q reads sequentially (each thread starting at a random block) instead
	of at random offsets. -W skips reading the files once before the
	measurement (when they are known to be cached already, for instance to
	profile only the measurement).

	With -m separate, "path.<n>" is used for thread n. Files that are
	created are removed again, unless -k is given.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


struct thread_args {
	int			fd;
	off_t		blocks;
	size_t		blockSize;
	uint64_t	seed;
	bool		sequential;
	uint64_t	ops;
	int			error;
};


static pthread_barrier_t sStartBarrier;
static volatile int sStop;


static uint64_t
now_ns()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}


static void*
reader(void* data)
{
	thread_args* args = (thread_args*)data;
	char* buffer = (char*)malloc(args->blockSize);
	if (buffer == NULL) {
		args->error = ENOMEM;
		return NULL;
	}
	memset(buffer, 0, args->blockSize);

	uint64_t x = args->seed | 1;
	uint64_t ops = 0;
	off_t next = args->blocks > 1 ? (off_t)(x % (uint64_t)args->blocks) : 0;

	// wait for all threads to be created
	pthread_barrier_wait(&sStartBarrier);

	while (!sStop) {
		off_t offset = 0;
		if (args->sequential) {
			offset = next * args->blockSize;
			if (++next >= args->blocks)
				next = 0;
		} else if (args->blocks > 1) {
			// xorshift64
			x ^= x << 13;
			x ^= x >> 7;
			x ^= x << 17;
			offset = (off_t)(x % (uint64_t)args->blocks) * args->blockSize;
		}
		ssize_t bytes = pread(args->fd, buffer, args->blockSize, offset);
		if (bytes != (ssize_t)args->blockSize) {
			args->error = bytes < 0 ? errno : EIO;
			break;
		}
		ops++;
	}

	args->ops = ops;
	free(buffer);
	return NULL;
}


static bool sWarm = true;


static int
open_file(const char* path, off_t size, bool* _created, off_t* _blocks,
	size_t blockSize)
{
	struct stat st;
	*_created = false;

	if (stat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
		int fd = open(path, O_RDONLY);
		*_blocks = 1;
		return fd;
	}

	if (stat(path, &st) != 0 || st.st_size < size) {
		int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd < 0)
			return -1;
		char* buffer = (char*)malloc(1024 * 1024);
		for (size_t i = 0; i < 1024 * 1024; i++)
			buffer[i] = (char)(i * 7 + 3);
		for (off_t written = 0; written < size; written += 1024 * 1024) {
			if (write(fd, buffer, 1024 * 1024) != 1024 * 1024) {
				free(buffer);
				close(fd);
				return -1;
			}
		}
		free(buffer);
		close(fd);
		*_created = true;
	} else
		size = st.st_size;

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	if (sWarm) {
		// read it once, so that it is cached
		char* buffer = (char*)malloc(1024 * 1024);
		while (read(fd, buffer, 1024 * 1024) > 0)
			;
		free(buffer);
	}

	*_blocks = size / blockSize;
	return fd;
}


int
main(int argc, char** argv)
{
	int threadCount = 1;
	int seconds = 3;
	bool separate = false;
	off_t size = 256LL * 1024 * 1024;
	size_t blockSize = 4096;
	bool keep = false;
	bool sequential = false;

	int option;
	while ((option = getopt(argc, argv, "t:s:m:S:b:qkW")) != -1) {
		switch (option) {
			case 't':
				threadCount = atoi(optarg);
				break;
			case 's':
				seconds = atoi(optarg);
				break;
			case 'm':
				separate = strcmp(optarg, "separate") == 0;
				break;
			case 'S':
				size = atoll(optarg) * 1024 * 1024;
				break;
			case 'b':
				blockSize = strtoul(optarg, NULL, 0);
				break;
			case 'k':
				keep = true;
				break;
			case 'q':
				sequential = true;
				break;
			case 'W':
				sWarm = false;
				break;
			default:
				fprintf(stderr, "usage: %s [-t threads] [-s seconds] "
					"[-m shared|separate] [-S MiB] [-b block size] [-q] [-k] "
					"path\n", argv[0]);
				return 2;
		}
	}
	if (optind >= argc || threadCount < 1 || blockSize == 0) {
		fprintf(stderr, "usage: %s [-t threads] [-s seconds] "
			"[-m shared|separate] [-S MiB] [-b block size] [-q] [-k] path\n",
			argv[0]);
		return 2;
	}
	const char* path = argv[optind];

	thread_args* args = (thread_args*)calloc(threadCount, sizeof(thread_args));
	pthread_t* threads = (pthread_t*)calloc(threadCount, sizeof(pthread_t));
	bool* created = (bool*)calloc(threadCount, sizeof(bool));
	char** paths = (char**)calloc(threadCount, sizeof(char*));

	int sharedFd = -1;
	off_t sharedBlocks = 0;
	for (int i = 0; i < threadCount; i++) {
		if (separate) {
			if (asprintf(&paths[i], "%s.%d", path, i) < 0)
				return 1;
			args[i].fd = open_file(paths[i], size, &created[i],
				&args[i].blocks, blockSize);
			if (args[i].fd < 0) {
				fprintf(stderr, "open %s: %s\n", paths[i], strerror(errno));
				return 1;
			}
		} else {
			if (sharedFd < 0) {
				paths[0] = strdup(path);
				sharedFd = open_file(path, size, &created[0], &sharedBlocks,
					blockSize);
				if (sharedFd < 0) {
					fprintf(stderr, "open %s: %s\n", path, strerror(errno));
					return 1;
				}
			}
			args[i].fd = sharedFd;
			args[i].blocks = sharedBlocks;
		}
		args[i].blockSize = blockSize;
		args[i].sequential = sequential;
		args[i].seed = 0x9e3779b97f4a7c15ULL * (i + 1);
	}

	pthread_barrier_init(&sStartBarrier, NULL, threadCount + 1);
	for (int i = 0; i < threadCount; i++) {
		if (pthread_create(&threads[i], NULL, reader, &args[i]) != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return 1;
		}
	}

	pthread_barrier_wait(&sStartBarrier);
	uint64_t start = now_ns();
	while (now_ns() - start < (uint64_t)seconds * 1000000000ULL)
		usleep(10000);
	sStop = 1;

	uint64_t total = 0;
	int error = 0;
	for (int i = 0; i < threadCount; i++) {
		pthread_join(threads[i], NULL);
		total += args[i].ops;
		if (args[i].error != 0)
			error = args[i].error;
	}
	uint64_t elapsed = now_ns() - start;

	printf("%s threads=%d mode=%s access=%s block=%zu ops=%llu seconds=%.3f "
		"ops_per_sec=%.0f\n", path, threadCount,
		separate ? "separate" : "shared", sequential ? "seq" : "random",
		blockSize,
		(unsigned long long)total, elapsed / 1e9,
		total / (elapsed / 1e9));

	for (int i = 0; i < threadCount; i++) {
		if (separate || i == 0) {
			close(args[i].fd);
			if (created[i] && !keep)
				unlink(paths[i]);
		}
		free(paths[i]);
	}

	if (error != 0) {
		fprintf(stderr, "read failed: %s\n", strerror(error));
		return 1;
	}
	return 0;
}

/* SPDX-License-Identifier: MIT */
/*
 * Stress test for libroot's allocator: many threads allocating, resizing
 * and freeing blocks of all size classes, blocks freed by other threads
 * (also after their owner exited), aligned allocations, fork() while other
 * threads allocate, memory given back to the system after large and
 * many small blocks were freed, and programs started with allocator
 * options in the environment.
 *
 *   malloc_stress_test [seconds]
 */
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>


enum {
	kThreadCount = 16,
	// Each slot holds 135 KB on average once all are in use (one block in 16
	// is up to 4 MB), so 16 threads with 4096 slots each need about 9 GB of
	// address space. A 32-bit team has 2 GB: there they get 256 slots each.
	kSlotCount = sizeof(void*) >= 8 ? 4096 : 256,
	kHandoffCount = 1024
};

static int sFailures;
static volatile int sStop;
static void* volatile sHandoff[kHandoffCount];


static void
check(int condition, const char* what)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", what);
		__atomic_add_fetch(&sFailures, 1, __ATOMIC_RELAXED);
	}
}


static uint32_t
next_random(uint32_t* state)
{
	*state ^= *state << 13;
	*state ^= *state >> 17;
	*state ^= *state << 5;
	return *state;
}


/* Sizes from 0 to 4 MB, mostly small. */
static size_t
random_size(uint32_t* state)
{
	uint32_t r = next_random(state);
	switch (r % 16) {
		case 0:
			return r % (4 << 20);
		case 1: case 2:
			return r % 65536;
		case 3: case 4: case 5:
			return r % 4096;
		default:
			return r % 256;
	}
}


struct block {
	unsigned char* pointer;
	size_t size;
	unsigned char pattern;
};


static void
fill(struct block* block)
{
	if (block->size > 0) {
		memset(block->pointer, block->pattern, block->size < 64
			? block->size : 64);
		block->pointer[block->size - 1] = block->pattern;
	}
}


static int
verify(const struct block* block)
{
	if (block->size == 0)
		return 1;
	size_t head = block->size < 64 ? block->size : 64;
	for (size_t i = 0; i < head; i++) {
		if (block->pointer[i] != block->pattern)
			return 0;
	}
	return block->pointer[block->size - 1] == block->pattern;
}


static void*
worker(void* cookie)
{
	uint32_t state = (uint32_t)(uintptr_t)cookie * 2654435761u + 1;
	struct block* blocks = calloc(kSlotCount, sizeof(struct block));
	check(blocks != NULL, "calloc of the block table");
	if (blocks == NULL)
		return NULL;

	while (!sStop) {
		struct block* block = &blocks[next_random(&state) % kSlotCount];
		if (block->pointer != NULL && !verify(block))
			check(0, "block contents");

		switch (next_random(&state) % 8) {
			case 0: case 1: case 2:
				free(block->pointer);
				block->size = random_size(&state);
				block->pointer = malloc(block->size);
				break;
			case 3:
			{
				size_t size = random_size(&state);
				unsigned char* pointer = realloc(block->pointer, size);
				if (pointer == NULL && size != 0)
					break;
				block->pointer = pointer;
				size_t kept = block->size < size ? block->size : size;
				for (size_t i = 0; i < kept && i < 64; i++) {
					if (pointer[i] != block->pattern) {
						check(0, "contents kept by realloc()");
						break;
					}
				}
				block->size = size;
				break;
			}
			case 4:
			{
				free(block->pointer);
				size_t alignment = (size_t)16 << (next_random(&state) % 12);
				block->size = random_size(&state);
				block->pointer = NULL;
				if (posix_memalign((void**)&block->pointer, alignment,
						block->size) != 0) {
					block->pointer = NULL;
				} else if (((uintptr_t)block->pointer & (alignment - 1))
						!= 0) {
					check(0, "posix_memalign() alignment");
				}
				break;
			}
			case 5:
			{
				free(block->pointer);
				block->size = random_size(&state);
				block->pointer = calloc(1, block->size);
				for (size_t i = 0; block->pointer != NULL
						&& i < block->size; i += 512) {
					if (block->pointer[i] != 0) {
						check(0, "calloc() memory is zeroed");
						break;
					}
				}
				break;
			}
			default:
			{
				// Hand the block to another thread, which frees it.
				unsigned index = next_random(&state) % kHandoffCount;
				void* old = __atomic_exchange_n(&sHandoff[index],
					block->pointer, __ATOMIC_ACQ_REL);
				free(old);
				block->pointer = NULL;
				block->size = 0;
				continue;
			}
		}

		if (block->pointer == NULL) {
			block->size = 0;
			continue;
		}
		if (malloc_usable_size(block->pointer) < block->size)
			check(0, "malloc_usable_size()");
		block->pattern = (unsigned char)next_random(&state);
		fill(block);
	}

	// Some blocks stay for other threads to free after this one exited.
	for (int i = 0; i < kSlotCount; i++) {
		if (i % 4 == 0) {
			void* old = __atomic_exchange_n(
				&sHandoff[i % kHandoffCount], blocks[i].pointer,
				__ATOMIC_ACQ_REL);
			free(old);
		} else
			free(blocks[i].pointer);
	}
	free(blocks);
	return NULL;
}


static void*
short_lived(void* cookie)
{
	(void)cookie;
	void* blocks[64];
	for (int i = 0; i < 64; i++)
		blocks[i] = malloc(i * 97);
	for (int i = 0; i < 64; i += 2)
		free(blocks[i]);
	for (int i = 1; i < 64; i += 2) {
		void* old = __atomic_exchange_n(&sHandoff[(i * 31) % kHandoffCount],
			blocks[i], __ATOMIC_ACQ_REL);
		free(old);
	}
	return NULL;
}


static void*
forker(void* cookie)
{
	(void)cookie;
	while (!sStop) {
		pid_t child = fork();
		if (child == 0) {
			// The child must be able to allocate, even though other threads
			// were allocating at the time of the fork.
			for (int i = 0; i < 1000; i++) {
				void* pointer = malloc(i * 13);
				void* other = malloc(70000);
				free(pointer);
				free(other);
			}
			_exit(0);
		}
		check(child > 0, "fork()");
		int status;
		if (child > 0) {
			check(waitpid(child, &status, 0) == child && WIFEXITED(status)
				&& WEXITSTATUS(status) == 0, "child allocating after fork()");
		}
		usleep(20000);
	}
	return NULL;
}


static size_t
team_memory(void)
{
	size_t total = 0;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		total += info.ram_size;
	return total;
}


static void
test_free_to_system(void)
{
	size_t before = team_memory();

	// Large blocks
	enum { kLargeCount = 16, kLargeSize = 32 << 20 };
	void* large[kLargeCount];
	for (int i = 0; i < kLargeCount; i++) {
		large[i] = malloc(kLargeSize);
		check(large[i] != NULL, "large malloc()");
		if (large[i] != NULL)
			memset(large[i], 1, kLargeSize);
	}
	size_t used = team_memory();
	for (int i = 0; i < kLargeCount; i++)
		free(large[i]);

	// Large blocks have their own mappings, which go back at once.
	size_t afterLarge = team_memory();

	// Many small blocks
	enum { kSmallCount = 1 << 20 };
	void** small = malloc(kSmallCount * sizeof(void*));
	check(small != NULL, "malloc() of the pointer table");
	for (int i = 0; small != NULL && i < kSmallCount; i++) {
		small[i] = malloc(200);
		if (small[i] != NULL)
			memset(small[i], 2, 200);
	}
	size_t usedSmall = team_memory();
	for (int i = 0; small != NULL && i < kSmallCount; i++)
		free(small[i]);
	free(small);

	// The memory of the small blocks goes back after a short delay, the next
	// time the allocator gets or returns memory of its own.
	size_t after = team_memory();
	for (int i = 0; i < 50 && after > before + (64 << 20); i++) {
		usleep(20000);
		void* blocks[2048];
		for (int k = 0; k < 2048; k++)
			blocks[k] = malloc(16384);
		for (int k = 0; k < 2048; k++)
			free(blocks[k]);
		after = team_memory();
	}

	printf("memory: before %zu MB, large blocks %zu MB, after their free() "
		"%zu MB, small blocks %zu MB, after their free() %zu MB\n",
		before >> 20, used >> 20, afterLarge >> 20, usedSmall >> 20,
		after >> 20);
	check(used >= before + (size_t)kLargeCount * kLargeSize / 2,
		"large blocks use memory");
	check(afterLarge < before + (64 << 20),
		"memory of large blocks given back at once");
	check(after < before + (64 << 20),
		"memory of small blocks given back");
}


static void
test_errors(void)
{
	// volatile: the compiler must not judge the size
	volatile size_t hugeSize = SIZE_MAX - 4096;
	// and must not drop the calls, which it may for an unused result
	void* volatile result;
	errno = 0;
	result = malloc(hugeSize);
	check(result == NULL && errno == ENOMEM,
		"malloc() of SIZE_MAX fails with ENOMEM");
	errno = 0;
	result = calloc(hugeSize / 2, 4);
	check(result == NULL && errno == ENOMEM,
		"calloc() overflow fails with ENOMEM");
	void* pointer = NULL;
	check(posix_memalign(&pointer, 3, 16) == EINVAL,
		"posix_memalign() with a bad alignment");
	pointer = malloc(0);
	check(pointer != NULL, "malloc(0)");
	free(pointer);
	free(NULL);
	pointer = aligned_alloc(4096, 8192);
	check(pointer != NULL && ((uintptr_t)pointer & 4095) == 0,
		"aligned_alloc()");
	free(pointer);
	pointer = memalign(1 << 20, 100);
	check(pointer != NULL && ((uintptr_t)pointer & ((1 << 20) - 1)) == 0,
		"memalign() of 1 MB alignment");
	free(pointer);
	pointer = valloc(100);
	check(pointer != NULL && ((uintptr_t)pointer & (B_PAGE_SIZE - 1)) == 0,
		"valloc()");
	free(pointer);
}


static int
environment_child(void)
{
	// The first allocation reads the options from the environment.
	void* volatile small = malloc(24);
	void* volatile large = malloc(64 << 20);
	int ok = small != NULL && large != NULL
		&& strtol("42", NULL, 10) == 42;
	free(large);
	free(small);
	return ok ? 0 : 1;
}


static void
test_environment(const char* program)
{
	// Options with values the allocator has to parse, valid and invalid.
	static const char* const kSettings[] = {
		"MIMALLOC_ARENA_RESERVE=16MiB",
		"MIMALLOC_ARENA_RESERVE=65536",
		"MIMALLOC_PURGE_DELAY=0",
		"MIMALLOC_PURGE_DELAY=-1",
		"MIMALLOC_ARENA_RESERVE=nonsense",
		"MIMALLOC_ARENA_RESERVE=99999999999999999999999",
		"MIMALLOC_VERBOSE=no"
	};
	for (size_t i = 0; i < sizeof(kSettings) / sizeof(kSettings[0]); i++) {
		char setting[128];
		snprintf(setting, sizeof(setting), "%s", kSettings[i]);
		pid_t child = fork();
		if (child == 0) {
			putenv(setting);
			execl(program, program, "--environment-child", (char*)NULL);
			_exit(2);
		}
		int status = -1;
		pid_t result = 0;
		for (int wait = 0; wait < 200 && result == 0; wait++) {
			result = waitpid(child, &status, WNOHANG);
			if (result == 0)
				usleep(50000);
		}
		if (result == 0) {
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
		}
		char what[192];
		snprintf(what, sizeof(what), "program started with %s", setting);
		check(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
			what);
	}
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--environment-child") == 0)
		return environment_child();

	int seconds = argc > 1 ? atoi(argv[1]) : 10;

	test_errors();
	test_environment(argv[0]);

	pthread_t threads[kThreadCount];
	for (int i = 0; i < kThreadCount; i++)
		pthread_create(&threads[i], NULL, worker, (void*)(uintptr_t)(i + 1));
	pthread_t forkThread;
	pthread_create(&forkThread, NULL, forker, NULL);

	time_t end = time(NULL) + seconds;
	int shortLived = 0;
	while (time(NULL) < end) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, short_lived, NULL) == 0) {
			pthread_join(thread, NULL);
			shortLived++;
		}
	}
	sStop = 1;
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);
	pthread_join(forkThread, NULL);
	for (int i = 0; i < kHandoffCount; i++)
		free(sHandoff[i]);

	test_free_to_system();

	printf("short-lived threads: %d\n", shortLived);
	if (sFailures != 0) {
		printf("malloc_stress_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("malloc_stress_test: PASS\n");
	return 0;
}

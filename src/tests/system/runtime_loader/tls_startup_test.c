/* SPDX-License-Identifier: MIT */
/*
 * Startup TLS in the static TLS block (see tls_startup_lib.c). Every thread
 * must see its own, freshly initialized copy, aligned as declared, also
 * after a library with dynamic TLS was loaded with dlopen(). Usage:
 *   tls_startup_test [library with TLS to dlopen()]
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>


int* tls_startup_data_address(void);
char* tls_startup_bss_address(void);
long* tls_startup_aligned_address(void);

enum { kThreadCount = 8 };

static int sFailures;
static pthread_barrier_t sBarrier;
static int* sAddresses[kThreadCount];


static void
check(int condition, const char* what)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", what);
		__atomic_add_fetch(&sFailures, 1, __ATOMIC_RELAXED);
	}
}


static void*
worker(void* cookie)
{
	int index = (int)(long)cookie;
	int* data = tls_startup_data_address();
	char* bss = tls_startup_bss_address();
	long* aligned = tls_startup_aligned_address();

	check(*data == 5, "initial value of .tdata");
	check(*aligned == 7, "initial value of aligned .tdata");
	check(((uintptr_t)aligned & 63) == 0, "alignment");
	int zero = 1;
	for (int i = 0; i < 4096; i++)
		zero &= bss[i] == 0;
	check(zero, ".tbss is zeroed");

	*data = 1000 + index;
	memset(bss, index + 1, 4096);
	sAddresses[index] = data;
	pthread_barrier_wait(&sBarrier);

	check(*data == 1000 + index, "own copy of .tdata");
	check(bss[0] == index + 1 && bss[4095] == index + 1, "own copy of .tbss");
	check(tls_startup_data_address() == data, "stable address");
	for (int i = 0; i < kThreadCount; i++) {
		if (i != index && sAddresses[i] == data)
			check(0, "distinct addresses");
	}
	return NULL;
}


static void
run_threads(void)
{
	pthread_t threads[kThreadCount];
	memset(sAddresses, 0, sizeof(sAddresses));
	pthread_barrier_init(&sBarrier, NULL, kThreadCount);
	for (int i = 0; i < kThreadCount; i++)
		pthread_create(&threads[i], NULL, worker, (void*)(long)i);
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);
	pthread_barrier_destroy(&sBarrier);
}


int
main(int argc, char** argv)
{
	check(*tls_startup_data_address() == 5, "main thread .tdata");
	run_threads();

	if (argc > 1) {
		void* handle = dlopen(argv[1], RTLD_NOW);
		check(handle != NULL, "dlopen of a library with TLS");
		run_threads();
		if (handle != NULL)
			dlclose(handle);
	}

	if (sFailures != 0) {
		printf("tls_startup_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("tls_startup_test: PASS\n");
	return 0;
}

/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Loads, uses and unloads a library with thread-local variables many times
	in a team whose threads live on, as input_server does with an input
	method that is uninstalled and installed again (found via Haiku ticket
	#20497). Every time the library is loaded,
	 - dlopen() must succeed: the TLS of an unloaded library must not use up
	   anything for good;
	 - the library's constructor and every thread must find the variables
	   with their initial values, not those the thread left in the previous
	   instance, and must be able to write them.
	The library is loaded in turns by the main thread and by another one.
	Last, two copies of the library with static TLS are loaded and unloaded
	together.

	Usage: tls_reload_test [<rounds> [<module>...]]
	The modules default to tls_reload_module.so (general-dynamic TLS) and
	tls_reload_ie_module.so (initial-exec TLS, which takes static TLS) next
	to the program. Prints PASS and exits with status 0.
*/


#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


enum {
	kThreadCount = 4,
		// besides the main thread
	kDefaultRounds = 300
};

typedef int (*is_initial_function)(void);
typedef void (*mark_function)(unsigned long);
typedef int (*is_marked_function)(unsigned long);
typedef int (*constructor_failed_function)(void);

static pthread_barrier_t sStart;
static pthread_barrier_t sDone;
static void (*sJob)(int thread);
static int sQuit;

static const char* sPath;
static int sRound;
static void* sImage;
static is_initial_function sIsInitial;
static mark_function sMark;
static is_marked_function sIsMarked;
static int sFailures[kThreadCount + 1];
static char sError[kThreadCount + 1][256];


static void
fault_handler(int signal)
{
	char message[128];
	int length = snprintf(message, sizeof(message),
		"FAIL: %s round %d: signal %d\n", sPath, sRound, signal);
	write(STDOUT_FILENO, message, length);
	_exit(1);
}


static void
fail(int thread, const char* what)
{
	if (sFailures[thread]++ == 0) {
		snprintf(sError[thread], sizeof(sError[thread]),
			"round %d, thread %d: %s", sRound, thread, what);
	}
}


static void
load_job(int thread)
{
	// in turns by the main thread (0) and thread 1
	if (thread != sRound % 2)
		return;

	sImage = dlopen(sPath, RTLD_NOW | RTLD_LOCAL);
	if (sImage == NULL) {
		char what[200];
		snprintf(what, sizeof(what), "dlopen: %s", dlerror());
		fail(thread, what);
		return;
	}

	sIsInitial = (is_initial_function)dlsym(sImage, "tls_reload_is_initial");
	sMark = (mark_function)dlsym(sImage, "tls_reload_mark");
	sIsMarked = (is_marked_function)dlsym(sImage, "tls_reload_is_marked");
	constructor_failed_function constructorFailed
		= (constructor_failed_function)dlsym(sImage,
			"tls_reload_constructor_failed");
	if (sIsInitial == NULL || sMark == NULL || sIsMarked == NULL
		|| constructorFailed == NULL) {
		fail(thread, "module lacks a function");
		dlclose(sImage);
		sImage = NULL;
		return;
	}
	if (constructorFailed())
		fail(thread, "the constructor did not see the initial values");
}


static void
use_job(int thread)
{
	if (sImage == NULL)
		return;

	unsigned long token = 0x1000UL * (sRound + 1) + thread * 2;
	if (!sIsInitial())
		fail(thread, "variables do not have their initial values");
	sMark(token);
	sched_yield();
	if (!sIsMarked(token))
		fail(thread, "variables lost what was written to them");
}


static void
unload_job(int thread)
{
	if (thread != sRound % 2 || sImage == NULL)
		return;
	if (dlclose(sImage) != 0)
		fail(thread, "dlclose failed");
	sImage = NULL;
}


static void*
worker(void* cookie)
{
	int thread = (int)(long)cookie;
	while (1) {
		pthread_barrier_wait(&sStart);
		if (sQuit)
			return NULL;
		sJob(thread);
		pthread_barrier_wait(&sDone);
	}
}


static void
run_job(void (*job)(int))
{
	sJob = job;
	pthread_barrier_wait(&sStart);
	job(0);
	pthread_barrier_wait(&sDone);
}


/*!	Returns the number of failed checks. */
static int
reload(const char* path, int rounds)
{
	sPath = path;
	memset(sFailures, 0, sizeof(sFailures));

	int failures = 0;
	for (sRound = 0; sRound < rounds && failures == 0; sRound++) {
		run_job(load_job);
		run_job(use_job);
		run_job(unload_job);
		for (int i = 0; i <= kThreadCount; i++)
			failures += sFailures[i];
	}

	for (int i = 0; i <= kThreadCount; i++) {
		if (sFailures[i] != 0)
			printf("%s: %s\n", path, sError[i]);
	}
	printf("%s %s: loaded %d times\n", failures == 0 ? "PASS" : "FAIL", path,
		failures == 0 ? rounds : sRound - 1);
	return failures;
}


static void*
load_and_check(const char* path, unsigned long token, int* failures)
{
	void* image = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (image == NULL) {
		printf("%s: round %d: dlopen: %s\n", path, sRound, dlerror());
		(*failures)++;
		return NULL;
	}

	is_initial_function isInitial
		= (is_initial_function)dlsym(image, "tls_reload_is_initial");
	mark_function mark = (mark_function)dlsym(image, "tls_reload_mark");
	if (isInitial == NULL || mark == NULL || !isInitial()) {
		printf("%s: round %d: variables do not have their initial values\n",
			path, sRound);
		(*failures)++;
	} else
		mark(token);
	return image;
}


/*!	Has two libraries loaded at a time, and unloads them in the order they
	were loaded in, so that the TLS of the first becomes free below that of
	the second. Returns the number of failed checks.
*/
static int
reload_pair(const char* path, int rounds)
{
	char copy[PATH_MAX];
	snprintf(copy, sizeof(copy), "/tmp/tls_reload_copy_%d.so", (int)getpid());
	FILE* in = fopen(path, "rb");
	FILE* out = fopen(copy, "wb");
	if (in == NULL || out == NULL) {
		printf("FAIL could not copy %s\n", path);
		return 1;
	}
	char buffer[4096];
	size_t bytes;
	while ((bytes = fread(buffer, 1, sizeof(buffer), in)) > 0)
		fwrite(buffer, 1, bytes, out);
	fclose(in);
	fclose(out);

	sPath = path;
	int failures = 0;
	for (sRound = 0; sRound < rounds && failures == 0; sRound++) {
		void* first = load_and_check(path, 1, &failures);
		void* second = load_and_check(copy, 2, &failures);
		if (first != NULL)
			dlclose(first);
		if (second != NULL)
			dlclose(second);
	}
	unlink(copy);

	printf("%s %s and a copy: loaded %d times\n",
		failures == 0 ? "PASS" : "FAIL", path,
		failures == 0 ? rounds : sRound - 1);
	return failures;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : kDefaultRounds;

	char defaults[2][PATH_MAX - 2];
	const char* const kNames[2]
		= { "tls_reload_module.so", "tls_reload_ie_module.so" };
	for (int i = 0; i < 2; i++) {
		strlcpy(defaults[i], argv[0], sizeof(defaults[i]));
		char* slash = strrchr(defaults[i], '/');
		if (slash != NULL)
			slash[1] = '\0';
		else
			defaults[i][0] = '\0';
		strlcat(defaults[i], kNames[i], sizeof(defaults[i]));
		if (defaults[i][0] != '/' && strchr(defaults[i], '/') == NULL) {
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "./%s", defaults[i]);
			strlcpy(defaults[i], path, sizeof(defaults[i]));
		}
	}

	signal(SIGSEGV, fault_handler);
	signal(SIGBUS, fault_handler);
	alarm(600);

	pthread_barrier_init(&sStart, NULL, kThreadCount + 1);
	pthread_barrier_init(&sDone, NULL, kThreadCount + 1);
	pthread_t threads[kThreadCount];
	for (long i = 0; i < kThreadCount; i++)
		pthread_create(&threads[i], NULL, worker, (void*)(i + 1));

	int failures = 0;
	if (argc > 2) {
		for (int i = 2; i < argc; i++)
			failures += reload(argv[i], rounds);
	} else {
		failures += reload(defaults[0], rounds);
		failures += reload(defaults[1], rounds);
		failures += reload_pair(defaults[1], rounds);
	}

	sQuit = 1;
	pthread_barrier_wait(&sStart);
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

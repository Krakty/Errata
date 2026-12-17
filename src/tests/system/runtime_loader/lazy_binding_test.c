/* SPDX-License-Identifier: MIT */
/*
 * Lazy PLT binding in runtime_loader. Run by test_lazy_binding.sh, which
 * builds liblazy.so (lazy_binding_lib.c), liblazy_version.so,
 * lazy_binding_module.so and liblazy_late.so next to this program.
 *
 *   lazy_binding_test all          everything below that must succeed
 *   lazy_binding_test call-missing calls a function that is not defined
 *                                  (must fail with "symbol lookup error")
 *
 * Without LD_BIND_NOW the program starts although liblazy.so may lack
 * lazy_missing(); with LD_BIND_NOW=1 it must not start then.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>


#define DECLARE(i) int lazy_f##i(int x);
#define DECLARE8(i) DECLARE(i##0) DECLARE(i##1) DECLARE(i##2) DECLARE(i##3) \
	DECLARE(i##4) DECLARE(i##5) DECLARE(i##6) DECLARE(i##7)
DECLARE8(1) DECLARE8(2) DECLARE8(3) DECLARE8(4) DECLARE8(5) DECLARE8(6)
DECLARE8(7) DECLARE8(8)

#define ENTRY(i) { lazy_f##i, i },
#define ENTRY8(i) ENTRY(i##0) ENTRY(i##1) ENTRY(i##2) ENTRY(i##3) \
	ENTRY(i##4) ENTRY(i##5) ENTRY(i##6) ENTRY(i##7)

double lazy_vector_args(double a, double b, double c, double d, double e,
	double f, double g, double h, int i1, int i2, int i3, int i4, int i5,
	int i6, double onStack, int intOnStack);
double lazy_variadic_sum(int count, ...);
int lazy_call_interposed(void);
int lazy_versioned(void);
int lazy_missing(void);


struct function {
	int (*function)(int);
	int offset;
};

/* lazy_f10 ... lazy_f17: the main thread's; the rest is shared. */
static const struct function sFunctions[] = {
	ENTRY8(2) ENTRY8(3) ENTRY8(4) ENTRY8(5) ENTRY8(6) ENTRY8(7) ENTRY8(8)
};
#define FUNCTION_COUNT (int)(sizeof(sFunctions) / sizeof(sFunctions[0]))

enum { kThreadCount = 16, kDlopenRounds = 200 };

static int sFailures;
static pthread_barrier_t sBarrier;
static const char* sDirectory;


static void
check(int condition, const char* what)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", what);
		__atomic_add_fetch(&sFailures, 1, __ATOMIC_RELAXED);
	}
}


/* Defined in the program: liblazy.so's call must bind to this one. */
int interposed(void);

int
interposed(void)
{
	return 100;
}


static void
test_arguments(void)
{
	double result = lazy_vector_args(1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5,
		1, 2, 3, 4, 5, 6, 9.5, 7);
	double expected = 1.5 + 2 * 2.5 + 3 * 3.5 + 4 * 4.5 + 5 * 5.5 + 6 * 6.5
		+ 7 * 7.5 + 8 * 8.5 + 9 * 1 + 10 * 2 + 11 * 3 + 12 * 4 + 13 * 5
		+ 14 * 6 + 15 * 9.5 + 16 * 7;
	check(result == expected, "vector and integer arguments");

	check(lazy_variadic_sum(5, 1.0, 2.0, 3.0, 4.0, 5.5) == 15.5,
		"variadic arguments");
	check(lazy_call_interposed() == 100, "interposition by the program");
	check(lazy_versioned() == 2, "symbol version LAZY_2");
}


static void*
thread_worker(void* cookie)
{
	int seed = (int)(long)cookie;
	pthread_barrier_wait(&sBarrier);

	// Every thread starts at another function, so that several threads bind
	// different and the same slots at the same time.
	for (int i = 0; i < FUNCTION_COUNT; i++) {
		const struct function* function
			= &sFunctions[(i + seed * 7) % FUNCTION_COUNT];
		if (function->function(seed) != seed + function->offset)
			check(0, "lazily bound function in a thread");
	}
	return NULL;
}


static void
test_threads(void)
{
	pthread_t threads[kThreadCount];
	pthread_barrier_init(&sBarrier, NULL, kThreadCount);
	for (int i = 0; i < kThreadCount; i++)
		pthread_create(&threads[i], NULL, thread_worker, (void*)(long)i);
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);
	pthread_barrier_destroy(&sBarrier);
}


static void*
open_in_directory(const char* name, int flags)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/%s", sDirectory, name);
	void* handle = dlopen(path, flags);
	if (handle == NULL)
		fprintf(stderr, "dlopen(%s): %s\n", path, dlerror());
	return handle;
}


static void*
dlopen_worker(void* cookie)
{
	(void)cookie;
	for (int round = 0; round < kDlopenRounds; round++) {
		void* module = open_in_directory("lazy_binding_module.so", RTLD_LAZY);
		if (module == NULL) {
			check(0, "dlopen in a thread");
			return NULL;
		}
		int (*sum)(int) = (int (*)(int))dlsym(module, "module_sum");
		if (sum == NULL || sum(round) != 2 * round + 10 + 87)
			check(0, "lazily bound call in a dlopen()ed module");
		dlclose(module);
	}
	return NULL;
}


static void
test_dlopen(void)
{
	pthread_t threads[kThreadCount];
	for (int i = 0; i < kThreadCount; i++)
		pthread_create(&threads[i], NULL, dlopen_worker, NULL);
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);

	// Bind to a library that is loaded with RTLD_GLOBAL after the module.
	// The binding keeps that library loaded after its own dlclose().
	void* module = open_in_directory("lazy_binding_module.so", RTLD_LAZY);
	check(module != NULL, "dlopen of the module");
	if (module == NULL)
		return;
	int (*callLate)(void) = (int (*)(void))dlsym(module, "module_call_late");
	void* late = open_in_directory("liblazy_late.so", RTLD_LAZY | RTLD_GLOBAL);
	check(late != NULL, "dlopen of liblazy_late.so");
	if (callLate == NULL || late == NULL)
		return;
	check(callLate() == 77, "binding to a later RTLD_GLOBAL library");
	dlclose(late);
	check(callLate() == 77, "call after dlclose() of the bound library");
	dlclose(module);
}


static volatile int sSignalCalls;


static void
signal_handler(int signal)
{
	(void)signal;
	int call = sSignalCalls++;
	const struct function* function = &sFunctions[call % FUNCTION_COUNT];
	if (function->function(call) != call + function->offset)
		check(0, "lazily bound call in a signal handler");
}


static void
test_signals(void)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = signal_handler;
	sigaction(SIGALRM, &action, NULL);

	struct itimerval timer;
	memset(&timer, 0, sizeof(timer));
	timer.it_interval.tv_usec = 200;
	timer.it_value.tv_usec = 200;
	setitimer(ITIMER_REAL, &timer, NULL);

	// dlopen() and dlclose() take the binding lock for writing while the
	// handler binds (or calls) through the program's PLT.
	for (int round = 0; round < 100; round++) {
		void* module = open_in_directory("lazy_binding_module.so", RTLD_LAZY);
		if (module == NULL) {
			check(0, "dlopen with signals");
			break;
		}
		int (*sum)(int) = (int (*)(int))dlsym(module, "module_sum");
		if (sum == NULL || sum(round) != 2 * round + 97)
			check(0, "module call with signals");
		dlclose(module);
	}

	memset(&timer, 0, sizeof(timer));
	setitimer(ITIMER_REAL, &timer, NULL);
	// A signal may still be pending: it must not end the program.
	signal(SIGALRM, SIG_IGN);
	printf("signal handler calls: %d\n", sSignalCalls);
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s (all | call-missing)\n", argv[0]);
		return 2;
	}

	char* directory = strdup(argv[0]);
	char* slash = strrchr(directory, '/');
	if (slash != NULL)
		*slash = '\0';
	else
		strcpy(directory, ".");
	sDirectory = directory;

	if (strcmp(argv[1], "call-missing") == 0) {
		printf("lazy_missing() = %d\n", lazy_missing());
		return 0;
	}

	// With LD_BIND_NOW, dlopen() resolves the module's lazy_late() at once:
	// make it available.
	const char* bindNow = getenv("LD_BIND_NOW");
	if (bindNow != NULL && bindNow[0] != '\0'
		&& open_in_directory("liblazy_late.so", RTLD_NOW | RTLD_GLOBAL)
			== NULL) {
		return 1;
	}

	// The main thread binds lazy_f10 ... lazy_f17 first, while no other
	// thread exists yet.
	check(lazy_f10(1) == 11 && lazy_f17(1) == 18, "first binding");
	test_arguments();
	test_threads();
	test_dlopen();
	test_signals();

	if (sFailures != 0) {
		printf("lazy_binding_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("lazy_binding_test: PASS\n");
	return 0;
}

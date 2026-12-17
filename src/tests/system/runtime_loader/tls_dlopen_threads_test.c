/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	Dynamic TLS of libraries loaded with dlopen() while other threads use
	dynamic TLS.

	"race": threads already running use the TLS of the loaded copies of
	tls_dlopen_threads_module.so, and new threads keep being started that use
	it for the first time, while the main thread loads more copies. Each copy
	has a TLS block, so every dlopen() registers a new TLS template in
	runtime_loader, and from time to time the template table grows. Every
	block a thread sees must have the module's initial contents, or what the
	thread itself put there. As the TLS blocks of all threads come from the
	runtime_loader heap, the heap also has to grow meanwhile, in particular
	when a thread enlarges its dynamic thread vector.

	"reuse": a library that gets the DSO slot of an unloaded one must not see
	the TLS block a thread had for the unloaded one, also when the thread
	used dynamic TLS of another library between the dlclose() and the
	dlopen().

	Each round runs in a child process, so that a crash is counted instead of
	ending the test; the child reports a fault itself rather than leaving it
	to debug_server, which would wait for the user. Usage:
		tls_dlopen_threads_test [<module> [<rounds>]]
	<module> defaults to tls_dlopen_threads_module.so next to the program.
	The program prints PASS and exits with status 0.
*/


#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


enum {
	kCrashed = 3,
	kCopyCount = 160,
	kHammerCount = 16,
	kSpawnerCount = 8,
	kDefaultRounds = 30
};

typedef int (*check_function)(unsigned long token);
typedef int (*initial_function)(void);

static char sCopies[kCopyCount][PATH_MAX];
static check_function sChecks[kCopyCount];
static atomic_int sLoaded;
static atomic_int sStop;
static atomic_int sFailures;
static atomic_ulong sNextToken = 1;
static atomic_ulong sPasses[kHammerCount];
static const char* sRoundName;
static int sRound;


static void
fault_handler(int signal, siginfo_t* info, void* _context)
{
	void* instruction = NULL;
#if defined(__x86_64__)
	instruction = (void*)((ucontext_t*)_context)->uc_mcontext.rip;
#else
	(void)_context;
#endif
	Dl_info symbol;
	if (instruction == NULL || dladdr(instruction, &symbol) == 0
		|| symbol.dli_sname == NULL) {
		symbol.dli_sname = "?";
		symbol.dli_saddr = instruction;
	}

	char message[256];
	int length = snprintf(message, sizeof(message),
		"%s round %d: signal %d, address %p, at %p (%s + %#lx)\n",
		sRoundName, sRound, signal, info->si_addr, instruction,
		symbol.dli_sname,
		(unsigned long)((char*)instruction - (char*)symbol.dli_saddr));
	write(STDERR_FILENO, message, length);
	_exit(kCrashed);
}


static int
copy_file(const char* from, const char* to)
{
	int in = open(from, O_RDONLY);
	if (in < 0)
		return -1;
	int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (out < 0) {
		close(in);
		return -1;
	}

	char buffer[16384];
	ssize_t bytesRead;
	int result = 0;
	while ((bytesRead = read(in, buffer, sizeof(buffer))) > 0) {
		if (write(out, buffer, bytesRead) != bytesRead) {
			result = -1;
			break;
		}
	}
	if (bytesRead < 0)
		result = -1;

	close(in);
	close(out);
	return result;
}


static void*
open_copy(int index)
{
	void* image = dlopen(sCopies[index], RTLD_NOW | RTLD_LOCAL);
	if (image == NULL) {
		fprintf(stderr, "dlopen(%s): %s\n", sCopies[index], dlerror());
		_exit(2);
	}
	return image;
}


static check_function
check_of(void* image)
{
	check_function check = (check_function)dlsym(image, "tls_check_and_mark");
	if (check == NULL) {
		fprintf(stderr, "dlsym: %s\n", dlerror());
		_exit(2);
	}
	return check;
}


static int
touch_loaded(unsigned long token)
{
	int failures = 0;
	int loaded = atomic_load_explicit(&sLoaded, memory_order_acquire);
	for (int i = 0; i < loaded; i++)
		failures += sChecks[i](token);
	return failures;
}


static void*
hammer(void* cookie)
{
	atomic_ulong* passes = &sPasses[(intptr_t)cookie];
	unsigned long token = atomic_fetch_add(&sNextToken, 1) << 8 | 0x5a;
	int failures = 0;
	while (!atomic_load_explicit(&sStop, memory_order_relaxed)) {
		failures += touch_loaded(token);
		atomic_fetch_add_explicit(passes, 1, memory_order_release);
	}
	atomic_fetch_add(&sFailures, failures);
	return NULL;
}


static void*
short_lived(void* cookie)
{
	(void)cookie;
	unsigned long token = atomic_fetch_add(&sNextToken, 1) << 8 | 0xa5;
	atomic_fetch_add(&sFailures, touch_loaded(token) + touch_loaded(token));
	return NULL;
}


static void*
spawner(void* cookie)
{
	(void)cookie;
	while (!atomic_load_explicit(&sStop, memory_order_relaxed)) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, short_lived, NULL) != 0) {
			atomic_fetch_add(&sFailures, 1);
			break;
		}
		pthread_join(thread, NULL);
	}
	return NULL;
}


/*!	Waits until every hammer has gone over all loaded libraries, the newest
	one included. A fixed number of sched_yield() calls was not enough
	with more hammers than CPUs: each yield could wait a full quantum, and
	the round ran into the alarm.
*/
static void
wait_for_hammers(void)
{
	unsigned long start[kHammerCount];
	for (int i = 0; i < kHammerCount; i++)
		start[i] = atomic_load_explicit(&sPasses[i], memory_order_acquire);
	for (int i = 0; i < kHammerCount; i++) {
		// the pass running at the store may have read the old count
		while (atomic_load_explicit(&sPasses[i], memory_order_acquire)
				< start[i] + 2)
			sched_yield();
	}
}


/*!	Loads the copies one by one while other threads use the TLS of those
	already loaded. Returns the number of failed checks.
*/
static int
race_round(void)
{
	sChecks[0] = check_of(open_copy(0));
	atomic_store(&sLoaded, 1);

	pthread_t hammers[kHammerCount];
	pthread_t spawners[kSpawnerCount];
	for (int i = 0; i < kHammerCount; i++) {
		if (pthread_create(&hammers[i], NULL, hammer, (void*)(intptr_t)i)
				!= 0)
			return 1;
	}
	for (int i = 0; i < kSpawnerCount; i++) {
		if (pthread_create(&spawners[i], NULL, spawner, NULL) != 0)
			return 1;
	}

	for (int i = 1; i < kCopyCount; i++) {
		sChecks[i] = check_of(open_copy(i));
		atomic_store_explicit(&sLoaded, i + 1, memory_order_release);
		wait_for_hammers();
	}

	atomic_store(&sStop, 1);
	for (int i = 0; i < kHammerCount; i++)
		pthread_join(hammers[i], NULL);
	for (int i = 0; i < kSpawnerCount; i++)
		pthread_join(spawners[i], NULL);

	// a thread started after all the loads
	pthread_t late;
	if (pthread_create(&late, NULL, short_lived, NULL) != 0)
		return 1;
	pthread_join(late, NULL);

	return atomic_load(&sFailures);
}


/*!	Unloads a library whose TLS the main thread used, uses the TLS of another
	library, and loads a third one, which gets the DSO slot of the first.
	Returns the number of failed checks.
*/
static int
reuse_round(void)
{
	int failures = 0;

	void* other = open_copy(0);
	check_function checkOther = check_of(other);
	failures += checkOther(1);

	void* unloaded = open_copy(1);
	failures += check_of(unloaded)(2);
	if (dlclose(unloaded) != 0)
		return failures + 1;

	// the generation changed: this access brings the thread up to date
	failures += checkOther(1);

	void* reused = open_copy(2);
	initial_function isInitial
		= (initial_function)dlsym(reused, "tls_is_initial");
	if (isInitial == NULL)
		return failures + 1;
	if (!isInitial()) {
		fprintf(stderr, "reuse: new library sees the TLS block of the "
			"unloaded one\n");
		failures++;
	}
	failures += check_of(reused)(3);

	dlclose(reused);
	dlclose(other);
	return failures;
}


/*!	Runs \a function in a child process. Returns 0 if it passed, 1 if it
	reported failures, and 2 if it crashed or hung.
*/
static int
run_child(int (*function)(void), const char* name, int round)
{
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		exit(2);
	}
	if (child == 0) {
		sRoundName = name;
		sRound = round;
		struct sigaction action;
		memset(&action, 0, sizeof(action));
		action.sa_sigaction = fault_handler;
		action.sa_flags = SA_SIGINFO;
		sigaction(SIGSEGV, &action, NULL);
		sigaction(SIGBUS, &action, NULL);
		sigaction(SIGILL, &action, NULL);
		sigaction(SIGFPE, &action, NULL);
		alarm(120);
		int failures = function();
		if (failures != 0)
			fprintf(stderr, "%s round %d: %d failed checks\n", name, round,
				failures);
		_exit(failures != 0 ? 1 : 0);
	}

	int status;
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR) {
			perror("waitpid");
			exit(2);
		}
	}
	if (WIFSIGNALED(status)) {
		fprintf(stderr, "%s round %d: killed by signal %d (%s)\n", name,
			round, WTERMSIG(status), strsignal(WTERMSIG(status)));
		return 2;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) > 1) {
		if (WIFEXITED(status) && WEXITSTATUS(status) == kCrashed)
			return 2;
		fprintf(stderr, "%s round %d: exit status %d\n", name, round,
			WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return 2;
	}
	return WEXITSTATUS(status);
}


int
main(int argc, char** argv)
{
	char module[PATH_MAX];
	if (argc > 1) {
		snprintf(module, sizeof(module), "%s", argv[1]);
	} else {
		const char* slash = strrchr(argv[0], '/');
		int length = slash != NULL ? (int)(slash - argv[0]) : 1;
		snprintf(module, sizeof(module), "%.*s/tls_dlopen_threads_module.so",
			length, slash != NULL ? argv[0] : ".");
	}
	int rounds = argc > 2 ? atoi(argv[2]) : kDefaultRounds;

	char directory[] = "/tmp/tls_dlopen_threads.XXXXXX";
	if (mkdtemp(directory) == NULL) {
		perror("mkdtemp");
		return 2;
	}
	for (int i = 0; i < kCopyCount; i++) {
		snprintf(sCopies[i], sizeof(sCopies[i]), "%s/tls_%03d.so", directory,
			i);
		if (copy_file(module, sCopies[i]) != 0) {
			fprintf(stderr, "copying %s: %s\n", module, strerror(errno));
			return 2;
		}
	}

	int reuseFailed = run_child(reuse_round, "reuse", 0) != 0;

	int raceFailed = 0;
	int raceCrashed = 0;
	for (int round = 0; round < rounds; round++) {
		int result = run_child(race_round, "race", round);
		raceFailed += result == 1;
		raceCrashed += result == 2;
	}

	for (int i = 0; i < kCopyCount; i++)
		unlink(sCopies[i]);
	rmdir(directory);

	int passed = !reuseFailed && raceFailed == 0 && raceCrashed == 0;
	printf("%s reuse=%s race: rounds=%d failed=%d crashed=%d\n",
		passed ? "PASS" : "FAIL", reuseFailed ? "FAIL" : "ok", rounds,
		raceFailed, raceCrashed);
	return passed ? 0 : 1;
}

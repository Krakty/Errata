/*
 * Copyright 2026, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


/*!	A fault with SIGSEGV ignored or blocked must terminate the team with
	SIGSEGV: the faulting instruction can't be continued, so the kernel
	forces the signal with its default action instead of running the
	instruction again forever.

	Without an argument both cases are run in child processes and checked:
	the exit status is 0 when both children were killed by SIGSEGV. With an
	argument the case is run in this process, with the debugger left
	enabled: "ignored" or "blocked".
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const int kDeadlineSeconds = 30;


static void
fault(bool blocked)
{
	const uint PAGE_SIZE = sysconf(_SC_PAGESIZE);

	if (!blocked) {
		struct sigaction signalAction;
		sigemptyset(&signalAction.sa_mask);
		signalAction.sa_flags = 0;
		signalAction.sa_handler = SIG_IGN;
		sigaction(SIGSEGV, &signalAction, NULL);
	} else {
		sigset_t signal_mask;
		sigemptyset (&signal_mask);
		sigaddset(&signal_mask, SIGSEGV);
		pthread_sigmask (SIG_BLOCK, &signal_mask, NULL);
	}

	char* addr = (char*)mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	memset(addr, 0, PAGE_SIZE);
	mprotect(addr, PAGE_SIZE, 0);

	volatile int x = *(int *)(addr);
	(void)x;
}


static bool
run_case(const char* name, bool blocked)
{
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: %s: fork: %s\n", name, strerror(errno));
		return false;
	}
	if (child == 0) {
		// Without this the fault is first reported to the debug_server,
		// which asks the user what to do or kills the team itself.
		disable_debugger(1);
		fault(blocked);
		_exit(0);
	}

	int status = 0;
	bool done = false;
	for (int i = 0; i < kDeadlineSeconds * 100; i++) {
		if (waitpid(child, &status, WNOHANG) == child) {
			done = true;
			break;
		}
		usleep(10000);
	}
	if (!done) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		printf("FAIL: %s: still running after %d s\n", name,
			kDeadlineSeconds);
		return false;
	}
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV) {
		printf("FAIL: %s: status %#x, not killed by SIGSEGV\n", name,
			status);
		return false;
	}
	printf("PASS: %s: killed by SIGSEGV\n", name);
	return true;
}


int
main(int argc, char *argv[])
{
	if (argc > 1) {
		// "0" and "1" are what the test took before it checked itself
		fault(strcmp(argv[1], "blocked") == 0 || atoi(argv[1]) != 0);
		return 0;
	}

	bool ok = run_case("fault with SIGSEGV ignored", false);
	ok = run_case("fault with SIGSEGV blocked", true) && ok;
	return ok ? 0 : 1;
}

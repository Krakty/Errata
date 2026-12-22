/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks how a GUI application fails when the app_server has no desktop
	(no display; Haiku tickets #18165 and #14905). It used to exit with
	status 0, so the launch_daemon logged "No error" and couldn't tell the
	failure from a normal exit, or to drop into the debugger with "Can't
	reconnect to app server!".

	Run it on a system without a display: a child process creates a
	BApplication, and it must exit with a failure status, not succeed,
	crash or stop in the debugger. With a desktop the test is skipped.
*/


#include <Application.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>


int
main()
{
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: fork failed\n");
		return 1;
	}
	if (child == 0) {
		BApplication app("application/x-vnd.RenkuOS-no-app-server-exit-test");
		// only gets here with a desktop
		_exit(42);
	}

	// a child stuck in the debugger never exits; give it a while
	int status = 0;
	pid_t result = 0;
	for (int i = 0; i < 300 && result == 0; i++) {
		result = waitpid(child, &status, WNOHANG);
		if (result == 0)
			usleep(100000);
	}
	if (result == 0) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		printf("FAIL: the application did not exit (stopped in the "
			"debugger?)\n");
		return 1;
	}

	if (WIFEXITED(status) && WEXITSTATUS(status) == 42) {
		printf("SKIP: there is a desktop, run this without a display\n");
		return 0;
	}
	if (WIFSIGNALED(status)) {
		printf("FAIL: the application died with signal %d\n",
			WTERMSIG(status));
		return 1;
	}
	if (WEXITSTATUS(status) == 0) {
		printf("FAIL: the application exited with status 0 without an "
			"app_server desktop\n");
		return 1;
	}

	printf("PASS: the application exited with status %d\n",
		WEXITSTATUS(status));
	return 0;
}

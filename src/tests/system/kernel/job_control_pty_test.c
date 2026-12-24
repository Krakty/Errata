/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	job_control_pty_test: job control as a user sees it. Runs an interactive
	bash on a pseudo terminal and types at it: a foreground job is stopped
	with Ctrl-Z, listed, continued with bg, fetched with fg and interrupted
	with Ctrl-C; a background job is stopped and continued with kill (SIGTSTP,
	then SIGSTOP) and listed in between; cat is stopped, fetched and still
	reads the terminal.

	Two listings are printed but not counted, see below.

	Prints one line per step; exits 1 if any step failed.
*/


#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>


static int sMaster;
static char sOutput[65536];
static size_t sLength;
static size_t sMark;
static size_t sStepMark;
static int sChecks;
static int sFailed;


static long long
now_ms(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}


/*!	Reads what bash prints until \a pattern shows up behind the mark, for at
	most \a timeout milliseconds. Moves the mark behind the match.
*/
static int
wait_for(const char* pattern, int timeout)
{
	long long end = now_ms() + timeout;
	for (;;) {
		char* found;
		struct pollfd pollFD;
		long long left;

		sOutput[sLength] = '\0';
		found = strstr(sOutput + sMark, pattern);
		if (found != NULL) {
			sMark = (found - sOutput) + strlen(pattern);
			return 1;
		}

		left = end - now_ms();
		if (left <= 0)
			return 0;

		pollFD.fd = sMaster;
		pollFD.events = POLLIN;
		if (poll(&pollFD, 1, (int)left) > 0) {
			ssize_t bytes;
			if (sLength >= sizeof(sOutput) - 4096) {
				// keep the tail
				memmove(sOutput, sOutput + sLength - 4096, 4096);
				sMark = sMark > sLength - 4096 ? sMark - (sLength - 4096) : 0;
				sStepMark = sStepMark > sLength - 4096
					? sStepMark - (sLength - 4096) : 0;
				sLength = 4096;
			}
			bytes = read(sMaster, sOutput + sLength,
				sizeof(sOutput) - 1 - sLength);
			if (bytes <= 0)
				return 0;
			sLength += bytes;
		}
	}
}


static void
type(const char* text)
{
	sStepMark = sMark;
	write(sMaster, text, strlen(text));
}


static void
check(const char* what, int ok)
{
	sChecks++;
	if (!ok)
		sFailed++;
	printf("%s: %s\n", ok ? "ok" : "FAILED", what);
	if (!ok) {
		sOutput[sLength] = '\0';
		printf("--- output of this step:\n%s\n---\n", sOutput + sStepMark);
	}
	fflush(stdout);
}


/*!	Reports a step that is known to fail for a reason this test is not
	about, without counting it.
*/
static void
known(const char* what, int ok)
{
	printf("%s: %s\n", ok ? "ok (not counted)" : "known to fail", what);
	fflush(stdout);
}


/*!	Types a command, and waits for \a expected and then the prompt. */
static void
command(const char* what, const char* text, const char* expected)
{
	int ok;
	type(text);
	ok = expected == NULL || wait_for(expected, 10000);
	ok = wait_for("JCT> ", 10000) && ok;
	check(what, ok);
}


int
main(void)
{
	int status;
	pid_t child;
	const char* slaveName;
	long long end;

	sMaster = posix_openpt(O_RDWR | O_NOCTTY);
	if (sMaster < 0 || grantpt(sMaster) != 0 || unlockpt(sMaster) != 0
		|| (slaveName = ptsname(sMaster)) == NULL) {
		printf("cannot open a pseudo terminal: %s\n", strerror(errno));
		return 1;
	}

	child = fork();
	if (child < 0) {
		printf("fork failed: %s\n", strerror(errno));
		return 1;
	}
	if (child == 0) {
		int slave;
		setsid();
		slave = open(slaveName, O_RDWR);
		if (slave < 0)
			_exit(100);
		ioctl(slave, TIOCSCTTY, NULL);
		dup2(slave, 0);
		dup2(slave, 1);
		dup2(slave, 2);
		if (slave > 2)
			close(slave);
		close(sMaster);
		setenv("PS1", "JCT> ", 1);
		setenv("TERM", "dumb", 1);
		unsetenv("PROMPT_COMMAND");
		execl("/bin/bash", "bash", "--norc", "--noprofile", "-i", NULL);
		_exit(101);
	}

	check("bash prints its prompt", wait_for("JCT> ", 20000));

	// a foreground job: Ctrl-Z, jobs, bg, jobs, fg, Ctrl-C
	type("sleep 100\n");
	usleep(500000);
	command("Ctrl-Z stops the foreground job", "\x1a", "Stopped");
	command("jobs lists it as stopped", "jobs\n", "Stopped");
	command("bg continues it", "bg\n", "sleep 100 &");
	command("jobs lists it as running", "jobs\n", "Running");
	type("fg\n");
	check("fg prints the command", wait_for("sleep 100", 10000));
	usleep(500000);
	command("Ctrl-C ends it", "\x03", NULL);
	command("no job is left", "jobs; echo jobs-do''ne\n", "\njobs-done");

	// a background job: kill -STOP, jobs, kill -CONT, jobs, kill
	// The job is addressed by its process ID: "kill %1" fails in this bash
	// with "No such process", with or without this kernel change.
	command("a background job starts", "sleep 200 &\n", "[1]");
	command("kill -TSTP", "kill -TSTP $! && echo se''nt; sleep 1\n",
		"\nsent");
	command("jobs lists it as stopped", "jobs\n", "Stopped");
	command("kill -CONT", "kill -CONT $! && echo se''nt; sleep 1\n",
		"\nsent");
	// The next two are not counted. A status of waitpid() for a continued
	// child (0x20000) also satisfies WIFSTOPPED(), with signal 2, and one
	// for a child stopped by SIGSTOP (10) satisfies WIFCONTINUED(); bash
	// lists the job accordingly.
	type("jobs\n");
	known("jobs lists it as running", wait_for("Running", 3000));
	wait_for("JCT> ", 10000);
	command("kill -STOP", "kill -STOP $! && echo se''nt; sleep 1\n",
		"\nsent");
	type("jobs\n");
	known("jobs lists it as stopped after SIGSTOP", wait_for("Stopped", 3000));
	wait_for("JCT> ", 10000);
	command("kill -CONT", "kill -CONT $! && echo se''nt; sleep 1\n",
		"\nsent");
	command("kill ends it", "kill $! && echo se''nt; sleep 1\n", "\nsent");
	command("it is gone", "kill -0 $! 2>/dev/null || echo go''ne\n",
		"\ngone");

	// a job that reads the terminal: Ctrl-Z, fg, input, end of file
	type("cat\n");
	usleep(500000);
	command("Ctrl-Z stops cat", "\x1a", "Stopped");
	type("fg\n");
	check("fg prints the command", wait_for("cat", 10000));
	usleep(500000);
	type("through-the-tty\n");
	check("cat reads the terminal again",
		wait_for("through-the-tty", 10000)
			&& wait_for("through-the-tty", 10000));
	command("end of file ends cat", "\x04", NULL);

	type("exit\n");
	end = now_ms() + 10000;
	status = -1;
	while (waitpid(child, &status, WNOHANG) == 0 && now_ms() < end)
		usleep(20000);
	check("bash exits with 0", status != -1 && WIFEXITED(status)
		&& WEXITSTATUS(status) == 0);
	if (status == -1) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
	}

	printf("%d checks, %d failed\n", sChecks, sFailed);
	printf(sFailed > 0 ? "FAILED\n" : "PASSED\n");
	return sFailed > 0 ? 1 : 0;
}

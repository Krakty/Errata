/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*	Checks syslog() across a restart of the syslog_daemon.

	syslog() kept the port of the syslog_daemon it first found. After that
	daemon had ended, sending failed, and the message went to stderr
	instead (LOG_CONS, the default), printed with the argument list that had
	already been used to format the message for the daemon: the caller
	crashed, or printed garbage. The user launch_daemon ended like that when
	it reported the restart of a service after the syslog_daemon had been
	killed, and took the session with it. And nothing a running program
	logged ever reached the restarted daemon.

	A child process logs a message, the syslog_daemon is killed, and the
	child logs messages with string arguments while there is none and after
	it was restarted. The child must not crash, each message must be
	complete either in /var/log/syslog or in what the child wrote to stderr,
	and the last message must be in /var/log/syslog.

	Kills the syslog_daemon: run it in a test system only.
*/


#include <OS.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>


static team_id
find_team(const char* name)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


static int
file_contains(const char* path, const char* text)
{
	char line[1024];
	int found = 0;
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return 0;
	while (fgets(line, sizeof(line), file) != NULL) {
		if (strstr(line, text) != NULL)
			found = 1;
	}
	fclose(file);
	return found;
}


int
main()
{
	char marker[64];
	char text[128];
	char errorPath[128];
	int missing = 0;
	int toChild[2];
	int status;
	int failures = 0;
	team_id daemon;
	team_id restarted = -1;
	pid_t child;
	int i;
	port_id ports[16];
	port_info portInfo;
	int32 portCookie = 0;
	int portCount = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(marker, sizeof(marker), "syslog-restart-test-%d", (int)getpid());

	snprintf(errorPath, sizeof(errorPath), "/tmp/%s.stderr", marker);

	daemon = find_team("servers/syslog_daemon");
	if (daemon < 0) {
		printf("FAIL: no syslog_daemon\n");
		return 1;
	}
	while (portCount < 16
		&& get_next_port_info(daemon, &portCookie, &portInfo) == B_OK) {
		ports[portCount++] = portInfo.port;
	}

	if (pipe(toChild) != 0)
		return 1;

	child = fork();
	if (child == 0) {
		char step;
		close(toChild[1]);
		if (freopen(errorPath, "w", stderr) == NULL)
			_exit(2);
		setvbuf(stderr, NULL, _IONBF, 0);
		// this finds the syslog_daemon
		syslog(LOG_INFO, "%s %s", marker, "before");
		// the syslog_daemon has been killed
		read(toChild[0], &step, 1);
		for (i = 0; i < 20; i++) {
			syslog(LOG_INFO, "%s %s %d %s", marker, "during", i,
				"a string argument");
		}
		// it runs again
		read(toChild[0], &step, 1);
		syslog(LOG_INFO, "%s %s", marker, "after");
		_exit(0);
	}
	close(toChild[0]);
	snooze(1000000);

	kill(daemon, SIGKILL);
	while (find_team("servers/syslog_daemon") == daemon)
		snooze(1000);
	// (its ports go a moment after the team is no longer listed: a
	// message written to one of them until then is accepted, and lost)
	for (i = 0; i < portCount; i++) {
		while (get_port_info(ports[i], &portInfo) == B_OK)
			snooze(1000);
	}
	write(toChild[1], "1", 1);

	for (i = 0; i < 600 && restarted < 0; i++) {
		restarted = find_team("servers/syslog_daemon");
		if (restarted < 0)
			snooze(100000);
	}
	if (restarted < 0) {
		printf("FAIL: the syslog_daemon was not restarted\n");
		failures++;
	}
	snooze(2000000);
	write(toChild[1], "2", 1);

	waitpid(child, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL: the process that logged ended with status %#x%s\n",
			status, WIFSIGNALED(status) ? " (a signal)" : "");
		failures++;
	} else
		printf("ok: logging without a syslog_daemon did not crash\n");

	snooze(2000000);
	for (i = 0; i < 20; i++) {
		snprintf(text, sizeof(text), "%s during %d a string argument",
			marker, i);
		if (!file_contains("/var/log/syslog", text)
			&& !file_contains(errorPath, text)) {
			missing++;
		}
	}
	if (missing > 0) {
		printf("FAIL: %d of the 20 messages logged without a syslog_daemon "
			"are neither in the syslog nor complete on stderr\n", missing);
		failures++;
	} else {
		printf("ok: the 20 messages logged without a syslog_daemon are in "
			"the syslog or on stderr\n");
	}
	unlink(errorPath);

	snprintf(text, sizeof(text), "%s after", marker);
	if (!file_contains("/var/log/syslog", text)) {
		printf("FAIL: the message logged after the restart is not in the "
			"syslog\n");
		failures++;
	} else
		printf("ok: the message logged after the restart is in the syslog\n");

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

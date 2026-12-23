/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*	Checks that syslog() does not wait for the launch_daemon without limit
	when the syslog_daemon it knew is gone.

	syslog() asks the launch_daemon for the port of the syslog_daemon, the
	first time it is called and again when that daemon has ended. The
	launch_daemon answers when it has launched the daemon, however long
	that takes. The second question comes in the middle of whatever the
	program does, maybe with its locks held: it must not take longer than
	a moment, and must not be repeated for every message.

	The test logs a message, kills the syslog_daemon, and stops the system
	launch_daemon with SIGSTOP, so that nobody answers. The next syslog()
	must return within 3 seconds, the one after that at once. After the
	launch_daemon was continued, messages must reach the syslog again.

	Stops the launch_daemon for some seconds and kills the syslog_daemon:
	run it in a test system only. A child continues the launch_daemon after
	12 seconds whatever happens.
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
		if (strstr(line, text) != NULL) {
			found = 1;
			break;
		}
	}
	fclose(file);
	return found;
}


static int
file_contains_both(const char* path, const char* text, const char* more)
{
	char line[1024];
	int found = 0;
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return 0;
	while (fgets(line, sizeof(line), file) != NULL) {
		if (strstr(line, text) != NULL && strstr(line, more) != NULL) {
			found = 1;
			break;
		}
	}
	fclose(file);
	return found;
}


/*	The syslog_daemon that was launched again is stopped, and more messages
	are logged than its port takes: syslog() must not wait for it for each
	of them, and what was not taken is counted.
*/
static int
test_stopped_daemon(const char* marker)
{
	char text[128];
	team_id daemon = find_team("servers/syslog_daemon");
	pid_t guard;
	bigtime_t start;
	bigtime_t longest = 0;
	bigtime_t total;
	int failures = 0;
	int found = 0;
	int i;

	if (daemon < 0) {
		printf("FAIL: no syslog_daemon to stop\n");
		return 1;
	}

	guard = fork();
	if (guard == 0) {
		snooze(40000000);
		kill(daemon, SIGCONT);
		_exit(0);
	}

	kill(daemon, SIGSTOP);
	start = system_time();
	for (i = 0; i < 600; i++) {
		bigtime_t before = system_time();
		syslog(LOG_INFO, "%s stopped daemon %d", marker, i);
		if (system_time() - before > longest)
			longest = system_time() - before;
	}
	total = system_time() - start;
	kill(daemon, SIGCONT);
	kill(guard, SIGKILL);
	waitpid(guard, NULL, 0);

	printf("600 messages for a syslog_daemon that is stopped took %.3f s, "
		"the longest syslog() %.3f s\n", total / 1000000.0,
		longest / 1000000.0);
	if (longest > 3000000 || total > 10000000) {
		printf("FAIL: syslog() waited for a syslog_daemon that does not "
			"read its port\n");
		failures++;
	} else {
		printf("ok: syslog() did not wait long for a syslog_daemon that "
			"does not read its port\n");
	}

	// when the daemon reads again, messages get through again (after the
	// pause in which no write waits), with the number of those that did
	// not
	for (i = 0; i < 30 && !found; i++) {
		snooze(1000000);
		snprintf(text, sizeof(text), "%s continued %d", marker, i);
		syslog(LOG_INFO, "%s", text);
		snooze(500000);
		found = file_contains("/var/log/syslog", text);
	}
	if (!found) {
		printf("FAIL: no message reached the syslog within 45 s after the "
			"syslog_daemon was continued\n");
		failures++;
	} else {
		printf("ok: message %d after the syslog_daemon was continued is in "
			"the syslog\n", i - 1);
	}

	return failures;
}


int
main(void)
{
	char marker[64];
	char text[128];
	port_info portInfo;
	team_id launchDaemon;
	team_id syslogDaemon;
	pid_t guard;
	bigtime_t start;
	bigtime_t first;
	bigtime_t second;
	port_id ports[16];
	int32 portCookie = 0;
	int portCount = 0;
	int failures = 0;
	int i;
	int found = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(marker, sizeof(marker), "syslog-wait-test-%d", (int)getpid());

	if (get_port_info(find_port("system:launch_daemon"), &portInfo) != B_OK) {
		printf("FAIL: no launch_daemon\n");
		return 1;
	}
	launchDaemon = portInfo.team;

	// this finds the syslog_daemon (not LOG_CONS: nothing goes to stderr)
	openlog("syslog-wait-test", 0, LOG_USER);
	syslog(LOG_INFO, "%s %s", marker, "before");
	snooze(500000);
	syslogDaemon = find_team("servers/syslog_daemon");
	if (syslogDaemon < 0) {
		printf("FAIL: no syslog_daemon\n");
		return 1;
	}
	while (portCount < 16
		&& get_next_port_info(syslogDaemon, &portCookie, &portInfo) == B_OK) {
		ports[portCount++] = portInfo.port;
	}

	guard = fork();
	if (guard == 0) {
		snooze(12000000);
		kill(launchDaemon, SIGCONT);
		_exit(0);
	}

	// nobody tells where the next syslog_daemon is
	kill(launchDaemon, SIGSTOP);
	kill(syslogDaemon, SIGKILL);
	while (find_team("servers/syslog_daemon") == syslogDaemon)
		snooze(1000);
	// (its ports go a moment after the team is no longer listed: a
	// message written to one of them until then is accepted, and lost)
	for (i = 0; i < portCount; i++) {
		port_info info;
		while (get_port_info(ports[i], &info) == B_OK)
			snooze(1000);
	}

	start = system_time();
	syslog(LOG_INFO, "%s %s", marker, "while stopped 1");
	first = system_time() - start;

	start = system_time();
	syslog(LOG_INFO, "%s %s", marker, "while stopped 2");
	second = system_time() - start;

	kill(launchDaemon, SIGCONT);
	kill(guard, SIGKILL);
	waitpid(guard, NULL, 0);

	printf("syslog() without a syslog_daemon and with a launch_daemon that "
		"does not answer took %.3f s, the next one %.3f s\n",
		first / 1000000.0, second / 1000000.0);
	if (first > 3000000) {
		printf("FAIL: syslog() waited for the launch_daemon\n");
		failures++;
	} else
		printf("ok: syslog() did not wait for the launch_daemon\n");
	if (second > 500000) {
		printf("FAIL: the next syslog() waited again\n");
		failures++;
	} else
		printf("ok: the next syslog() did not wait again\n");

	// with the launch_daemon back, the messages get through again
	for (i = 0; i < 30 && !found; i++) {
		snooze(1000000);
		snprintf(text, sizeof(text), "%s after %d", marker, i);
		syslog(LOG_INFO, "%s", text);
		snooze(500000);
		found = file_contains("/var/log/syslog", text);
	}
	if (!found) {
		printf("FAIL: no message reached the syslog within 45 s after the "
			"launch_daemon was continued\n");
		failures++;
	} else {
		printf("ok: message %d after the launch_daemon was continued is in "
			"the syslog\n", i - 1);
	}

	// the messages that were lost are counted, and the count is logged
	// with the first one that gets through
	snooze(1000000);
	if (!file_contains_both("/var/log/syslog", "syslog-wait-test",
			"messages were not logged while there was no syslog daemon")) {
		printf("FAIL: the syslog does not say how many messages were "
			"lost\n");
		failures++;
	} else
		printf("ok: the syslog says how many messages were lost\n");

	failures += test_stopped_daemon(marker);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

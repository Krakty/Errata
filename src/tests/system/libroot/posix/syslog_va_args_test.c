/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*	syslog() formats its arguments up to two times: for the syslog_daemon,
	and for stderr, with LOG_PERROR always and with LOG_CONS when the
	message could not be sent. It did both with the same argument list,
	which is used up after the first time: with LOG_PERROR every message
	with arguments, and with LOG_CONS (the default) every one logged after
	the syslog_daemon had ended, was printed from whatever followed the
	arguments, or crashed the caller.

	20 rounds: four processes, one for each combination of LOG_CONS and
	LOG_PERROR, log a message each, so that they know the syslog_daemon's
	port; the syslog_daemon is killed; each process then logs three messages
	with string and number arguments. No process may end by a signal, with
	LOG_PERROR every message must be complete on its stderr, and with
	LOG_CONS alone complete on stderr or in the syslog. At the end the
	syslog_daemon runs, and a message logged then is in the syslog.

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


#define ROUNDS		20
#define VARIANTS	4
#define MESSAGES	3

static const int kOptions[VARIANTS] = {
	0, LOG_CONS, LOG_PERROR, LOG_PERROR | LOG_CONS
};
static const char* const kOptionNames[VARIANTS] = {
	"no option", "LOG_CONS", "LOG_PERROR", "LOG_PERROR | LOG_CONS"
};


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


static void
format_text(char* text, size_t size, const char* marker, int round,
	int variant, int message)
{
	snprintf(text, size, "%s round %d variant %d message %d of %s, %ld",
		marker, round, variant, message, "a string argument", 123456789L);
}


static void
log_messages(const char* marker, int round, int variant, int fd)
{
	char step;
	int i;

	openlog("syslog_va_args_test", kOptions[variant], LOG_USER);

	// this finds the syslog_daemon
	syslog(LOG_INFO, "%s round %d variant %d %s", marker, round, variant,
		"before");

	// the syslog_daemon has been killed
	if (read(fd, &step, 1) != 1)
		_exit(3);
	for (i = 0; i < MESSAGES; i++) {
		syslog(LOG_INFO, "%s round %d variant %d message %d of %s, %ld",
			marker, round, variant, i, "a string argument", 123456789L);
	}
	_exit(0);
}


int
main()
{
	char marker[64];
	char text[256];
	char errorPath[VARIANTS][128];
	int failures = 0;
	int crashes = 0;
	int incomplete = 0;
	int onStderr = 0;
	int inSyslog = 0;
	int round;

	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(marker, sizeof(marker), "syslog-va-args-test-%d", (int)getpid());

	for (round = 0; round < ROUNDS; round++) {
		pid_t children[VARIANTS];
		int toChild[VARIANTS][2];
		port_id ports[16];
		port_info portInfo;
		int32 portCookie = 0;
		int portCount = 0;
		team_id daemon = -1;
		int variant;
		int i;

		for (i = 0; i < 600 && daemon < 0; i++) {
			daemon = find_team("servers/syslog_daemon");
			if (daemon < 0)
				snooze(100000);
		}
		if (daemon < 0) {
			printf("FAIL: round %d: no syslog_daemon\n", round);
			return 1;
		}
		// (let it get to its port)
		snooze(500000);
		while (portCount < 16
			&& get_next_port_info(daemon, &portCookie, &portInfo) == B_OK) {
			ports[portCount++] = portInfo.port;
		}

		for (variant = 0; variant < VARIANTS; variant++) {
			snprintf(errorPath[variant], sizeof(errorPath[variant]),
				"/tmp/%s.%d.%d.stderr", marker, round, variant);
			if (pipe(toChild[variant]) != 0)
				return 1;

			children[variant] = fork();
			if (children[variant] == 0) {
				for (i = 0; i <= variant; i++)
					close(toChild[i][1]);
				if (freopen(errorPath[variant], "w", stderr) == NULL)
					_exit(2);
				setvbuf(stderr, NULL, _IONBF, 0);
				log_messages(marker, round, variant, toChild[variant][0]);
			}
			close(toChild[variant][0]);
		}
		snooze(500000);

		kill(daemon, SIGKILL);
		while (find_team("servers/syslog_daemon") == daemon)
			snooze(1000);
		// (its ports go a moment after the team is no longer listed)
		for (i = 0; i < portCount; i++) {
			while (get_port_info(ports[i], &portInfo) == B_OK)
				snooze(1000);
		}

		for (variant = 0; variant < VARIANTS; variant++) {
			write(toChild[variant][1], "1", 1);
			close(toChild[variant][1]);
		}

		for (variant = 0; variant < VARIANTS; variant++) {
			int status = 0;
			waitpid(children[variant], &status, 0);
			if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
				printf("FAIL: round %d: the process that logged with %s "
					"ended with status %#x%s\n", round,
					kOptionNames[variant], status,
					WIFSIGNALED(status) ? " (a signal)" : "");
				crashes++;
			}
		}

		// what LOG_PERROR and LOG_CONS printed
		snooze(500000);
		for (variant = 1; variant < VARIANTS; variant++) {
			for (i = 0; i < MESSAGES; i++) {
				int printed;
				format_text(text, sizeof(text), marker, round, variant, i);
				printed = file_contains(errorPath[variant], text);
				if (printed)
					onStderr++;
				if ((kOptions[variant] & LOG_PERROR) != 0) {
					if (!printed) {
						printf("FAIL: round %d: message %d logged with %s "
							"is not complete on stderr\n", round, i,
							kOptionNames[variant]);
						incomplete++;
					}
				} else if (!printed) {
					if (file_contains("/var/log/syslog", text))
						inSyslog++;
					else {
						// the syslog_daemon may not have written it yet
						snooze(2000000);
						if (file_contains("/var/log/syslog", text))
							inSyslog++;
						else {
							printf("FAIL: round %d: message %d logged with "
								"%s is neither in the syslog nor complete "
								"on stderr\n", round, i,
								kOptionNames[variant]);
							incomplete++;
						}
					}
				}
			}
		}
		for (variant = 0; variant < VARIANTS; variant++)
			unlink(errorPath[variant]);
	}

	if (crashes > 0)
		failures++;
	else {
		printf("ok: %d rounds, %d processes each: none ended by a signal\n",
			ROUNDS, VARIANTS);
	}
	if (incomplete > 0)
		failures++;
	else {
		printf("ok: every message logged with LOG_PERROR or LOG_CONS is "
			"complete (%d on stderr, %d of LOG_CONS alone in the syslog)\n",
			onStderr, inSyslog);
	}

	// the syslog_daemon afterwards
	{
		team_id daemon = -1;
		int i;
		for (i = 0; i < 900 && daemon < 0; i++) {
			daemon = find_team("servers/syslog_daemon");
			if (daemon < 0)
				snooze(100000);
		}
		snooze(1000000);
		syslog(LOG_INFO, "%s %s", marker, "at the end");
		snooze(2000000);
		snprintf(text, sizeof(text), "%s at the end", marker);
		if (daemon < 0 || !file_contains("/var/log/syslog", text)) {
			printf("FAIL: %s at the end\n", daemon < 0
				? "no syslog_daemon runs"
				: "a message logged is not in the syslog");
			failures++;
		} else {
			printf("ok: the syslog_daemon runs at the end, and a message "
				"logged then is in the syslog\n");
		}
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

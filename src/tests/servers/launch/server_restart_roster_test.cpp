/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for the launch_daemons locking up after the registrar
	and then the app_server were restarted.

	A restarted registrar asks the running applications to register again.
	The user launch_daemon, which is never in the roster, registered as
	well. The registrar tells every application in the roster when the
	app_server has started, so after the next app_server restart the user
	launch_daemon tried to connect to the app_server, and asked the system
	launch_daemon where it is. The app_server is a job of the user
	launch_daemon: the request came back to the thread that was waiting for
	its answer. The next request the system launch_daemon passed on to the
	user launch_daemon ("launch_roster list") blocked the system
	launch_daemon as well, and with it everything that looks up a server.

	Kills the registrar, waits for its restart, kills the app_server, waits
	for its restart, then asks the launch_daemon for its jobs (as
	"launch_roster list" does) and the registrar for the application list,
	in a child process with a deadline. A request that isn't answered in
	time fails the test instead of blocking it.

	With "--together" the app_server is killed right after the registrar,
	while there is none. The kernel reports the end of a team through the
	registrar, and what it has to report while there is none is lost: the
	user launch_daemon never learned that the app_server had ended, and
	never restarted it.

	Run it in a test system with a display. It kills the registrar and the
	app_server.

	Usage: server_restart_roster_test [--together] [rounds]
		(default: 1)
*/


#include <LaunchRoster.h>
#include <List.h>
#include <OS.h>
#include <Roster.h>
#include <StringList.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const bigtime_t kRestartTimeout = 90000000;
static const bigtime_t kRequestTimeout = 15000000;


static team_id
find_team(const char* name)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		const char* args = info.args;
		const char* end = strchr(args, ' ');
		size_t length = end != NULL ? (size_t)(end - args) : strlen(args);
		size_t nameLength = strlen(name);
		if (length >= nameLength
			&& strncmp(args + length - nameLength, name, nameLength) == 0
			&& (length == nameLength || args[length - nameLength - 1] == '/')) {
			return info.team;
		}
	}
	return -1;
}


static team_id
kill_server(const char* name)
{
	team_id team = find_team(name);
	if (team < 0) {
		printf("FAIL: %s is not running\n", name);
		return -1;
	}

	if (kill(team, SIGKILL) != 0) {
		printf("FAIL: cannot kill %s (team %d): %s\n", name, (int)team,
			strerror(errno));
		return -1;
	}

	return team;
}


/*!	Waits until the launch_daemon has started the server \a name, which
	ran as \a team, again. Returns the new team, or -1.
*/
static team_id
wait_for_restart(const char* name, team_id team)
{
	bigtime_t start = system_time();
	while (system_time() - start < kRestartTimeout) {
		snooze(250000);
		team_id restarted = find_team(name);
		if (restarted >= 0 && restarted != team) {
			printf("ok: %s (team %d) was restarted as team %d after %.1f s\n",
				name, (int)team, (int)restarted,
				(system_time() - start) / 1000000.0);
			return restarted;
		}
	}

	printf("FAIL: %s (team %d) was not restarted within %d s\n", name,
		(int)team, (int)(kRestartTimeout / 1000000));
	return -1;
}


/*!	Kills the server \a name, and waits until the launch_daemon has
	started it again. Returns the new team, or -1.
*/
static team_id
restart_server(const char* name)
{
	team_id team = kill_server(name);
	if (team < 0)
		return -1;

	return wait_for_restart(name, team);
}


/*!	The requests, made in a child process: each one waits for its reply
	without a timeout.
*/
static int
ask_servers()
{
	BLaunchRoster launchRoster;

	// answered by the system launch_daemon alone
	BMessage info;
	status_t status = launchRoster.GetJobInfo("x-vnd.haiku-registrar", info);
	if (status != B_OK) {
		printf("FAIL: job info of the registrar: %s\n", strerror(status));
		return 1;
	}

	// needs the user launch_daemon, too
	BStringList jobs;
	status = launchRoster.GetJobs(NULL, jobs);
	if (status != B_OK) {
		printf("FAIL: list of jobs: %s\n", strerror(status));
		return 1;
	}
	if (!jobs.HasString("x-vnd.haiku-registrar", true)
		|| !jobs.HasString("x-vnd.haiku-app_server", true)) {
		printf("FAIL: the %d jobs listed lack the registrar or the "
			"app_server\n", (int)jobs.CountStrings());
		return 1;
	}

	// looks up the registrar with the launch_daemon, then asks it
	BList teams;
	BRoster roster;
	roster.GetAppList(&teams);
	if (teams.IsEmpty()) {
		printf("FAIL: the roster is empty\n");
		return 1;
	}

	printf("ok: %d jobs, %d applications in the roster\n",
		(int)jobs.CountStrings(), (int)teams.CountItems());
	return 0;
}


static bool
ask_servers_with_deadline()
{
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: fork: %s\n", strerror(errno));
		return false;
	}
	if (child == 0)
		_exit(ask_servers());

	bigtime_t start = system_time();
	while (system_time() - start < kRequestTimeout) {
		int childStatus;
		pid_t result = waitpid(child, &childStatus, WNOHANG);
		if (result == child) {
			if (WIFEXITED(childStatus) && WEXITSTATUS(childStatus) == 0)
				return true;
			if (!WIFEXITED(childStatus))
				printf("FAIL: the requesting process was killed\n");
			return false;
		}
		snooze(100000);
	}

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	printf("FAIL: the launch_daemon or the registrar did not answer within "
		"%d s\n", (int)(kRequestTimeout / 1000000));
	return false;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	bool together = argc > 1 && strcmp(argv[1], "--together") == 0;
	int rounds = argc > (together ? 2 : 1) ? atoi(argv[together ? 2 : 1]) : 1;

	// they have to answer before anything is killed, too
	if (!ask_servers_with_deadline())
		return 1;

	for (int round = 1; round <= rounds; round++) {
		if (rounds > 1)
			printf("round %d\n", round);

		if (together) {
			team_id registrar = kill_server("registrar");
			team_id appServer = kill_server("app_server");
			if (registrar < 0 || appServer < 0
				|| wait_for_restart("registrar", registrar) < 0
				|| wait_for_restart("app_server", appServer) < 0) {
				return 1;
			}
		} else {
			if (restart_server("registrar") < 0)
				return 1;
			// the applications register again
			snooze(3000000);

			if (restart_server("app_server") < 0)
				return 1;
		}
		// the app_server tells the registrar that it has started, which
		// tells the applications in the roster
		snooze(5000000);

		if (!ask_servers_with_deadline())
			return 1;
	}

	printf("PASS\n");
	return 0;
}

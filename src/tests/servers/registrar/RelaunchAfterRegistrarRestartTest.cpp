/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the launch_daemons still restart their services after the
	registrar was restarted: they launch through BRoster, which kept the
	dead registrar's messenger, so every relaunch failed with "Bad port ID"
	(the app_server and input_server among them).

	Kills the registrar, then the power_daemon (a service of the system
	launch_daemon) and Deskbar (a service of the user launch_daemon), and
	checks that both are started again. Run it in a test system only.
*/


#include <OS.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>


static team_id
find_team(const char* name, team_id except = -1)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (info.team != except && strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


static team_id
wait_for_new_team(const char* name, team_id old, bigtime_t timeout)
{
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		team_id team = find_team(name, old);
		if (team >= 0)
			return team;
		snooze(100000);
	}
	return -1;
}


static int
check_relaunch(const char* name)
{
	team_id team = find_team(name);
	if (team < 0) {
		printf("FAIL: %s doesn't run\n", name);
		return 1;
	}
	kill(team, SIGKILL);
	team_id restarted = wait_for_new_team(name, team, 15000000);
	if (restarted < 0) {
		printf("FAIL: %s was not started again\n", name);
		return 1;
	}
	printf("ok: %s was started again as team %d\n", name, (int)restarted);
	return 0;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);

	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}
	kill(registrar, SIGKILL);
	team_id restarted = wait_for_new_team("servers/registrar", registrar,
		30000000);
	if (restarted < 0) {
		printf("FAIL: the registrar was not restarted\n");
		return 1;
	}
	printf("the registrar was restarted as team %d\n", (int)restarted);
	snooze(3000000);

	int failures = check_relaunch("servers/power_daemon");
	failures += check_relaunch("/system/Deskbar");

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

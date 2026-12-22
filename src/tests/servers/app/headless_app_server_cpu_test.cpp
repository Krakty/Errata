/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that an app_server without a display (QEMU -vga none, Haiku
	tickets #18165 and #14905) stays idle. It can't create a desktop, so
	every application that connects is turned away, and the launch_daemon
	relaunches Tracker, Deskbar and other services about once a second. Each
	turned away connection recomputed the 32768 entry inverse colour map
	from scratch, which kept the app_server busy at about 15% of a CPU for
	as long as the system ran.

	Run it on a system without a display. Measures the CPU time of the
	app_server over a while and fails if it took more than 2% of the time.

	Usage: headless_app_server_cpu_test [seconds]
*/


#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static bigtime_t
team_cpu_time(team_id team)
{
	team_usage_info usage;
	if (get_team_usage_info(team, B_TEAM_USAGE_SELF, &usage) != B_OK)
		return -1;
	return usage.user_time + usage.kernel_time;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 20;

	team_id appServer = -1;
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		const char* name = strrchr(info.args, '/');
		name = name != NULL ? name + 1 : info.args;
		if (strncmp(name, "app_server", 10) == 0) {
			appServer = info.team;
			break;
		}
	}
	if (appServer < 0) {
		printf("FAIL: no app_server running\n");
		return 1;
	}

	bigtime_t start = system_time();
	bigtime_t startCPU = team_cpu_time(appServer);
	snooze(seconds * 1000000LL);
	bigtime_t elapsed = system_time() - start;
	bigtime_t used = team_cpu_time(appServer) - startCPU;

	double percent = 100.0 * used / elapsed;
	bool ok = startCPU >= 0 && percent <= 2.0;
	printf("%s: app_server used %.1f ms of CPU in %.1f s (%.2f%%)\n",
		ok ? "PASS" : "FAIL", used / 1000.0, elapsed / 1000000.0, percent);
	return ok ? 0 : 1;
}

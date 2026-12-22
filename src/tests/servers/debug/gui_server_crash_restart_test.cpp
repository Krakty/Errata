/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for the debug_server handling of crashed GUI servers:
	when the app_server, the input_server or the registrar crashed, the
	debug_server handed it to an interactive Debugger on the console and
	waited for someone to type there. The crashed thread held its locks
	meanwhile, so a crash froze the whole display for good, instead of the
	launch_daemon restarting the server.

	Injects a fault: makes a thread of the server enter the debugger with
	debug_thread(), as a crash does, and checks that the server is gone
	and running again (as a new team) within 60 seconds.

	The registrar has to be restarted as well. The kernel delivers its
	notifications, team deletions included, through the registrar, so the
	launch_daemon was never told that the registrar had ended, and never
	restarted it. The restarted registrar must also take over delivering
	the kernel's notifications (node monitoring and system watching): the
	test checks that a team creation notification arrives.

	Usage: gui_server_crash_restart_test [app_server|input_server|registrar]
		(default: app_server)
*/


#include <Message.h>
#include <OS.h>
#include <debugger.h>
#include <system_info.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>


extern char** environ;


static team_id
find_team(const char* name)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		const char* args = info.args;
		const char* leaf = strrchr(args, '/');
		leaf = leaf != NULL ? leaf + 1 : args;
		if (strncmp(leaf, name, strlen(name)) == 0
			&& (leaf[strlen(name)] == '\0' || leaf[strlen(name)] == ' ')) {
			return info.team;
		}
	}
	return -1;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char* name = argc > 1 ? argv[1] : "app_server";

	team_id team = find_team(name);
	if (team < 0) {
		printf("FAIL: %s is not running\n", name);
		return 1;
	}

	// The main thread of a team has the team's ID.
	status_t status = debug_thread(team);
	if (status != B_OK) {
		printf("FAIL: debug_thread(%d) for %s: %s\n", (int)team, name,
			strerror(status));
		return 1;
	}
	printf("%s (team %d) entered the debugger\n", name, (int)team);

	bigtime_t start = system_time();
	bool gone = false;
	team_id restarted = -1;
	while (system_time() - start < 60000000) {
		snooze(250000);
		team_info info;
		if (!gone && get_team_info(team, &info) != B_OK) {
			gone = true;
			printf("%s ended after %.1f s\n", name,
				(system_time() - start) / 1000000.0);
		}
		if (gone) {
			restarted = find_team(name);
			if (restarted >= 0)
				break;
		}
	}

	if (!gone) {
		printf("FAIL: %s still waits in the debugger after 60 s\n", name);
		return 1;
	}
	if (restarted < 0) {
		printf("FAIL: %s was not restarted\n", name);
		return 1;
	}

	printf("ok: %s was restarted as team %d after %.1f s\n", name,
		(int)restarted, (system_time() - start) / 1000000.0);

	if (strcmp(name, "registrar") == 0) {
		// the kernel's notifications have to arrive again
		snooze(2000000);
		port_id port = create_port(10, "notifications");
		__start_watching_system(-1, B_WATCH_SYSTEM_TEAM_CREATION, port, -1);
		const char* args[] = { "/bin/true", NULL };
		thread_id thread = load_image(1, args, (const char**)environ);
		if (thread >= 0) {
			resume_thread(thread);
			status_t exitStatus;
			wait_for_thread(thread, &exitStatus);
		}
		char buffer[1024];
		int32 code;
		ssize_t size = read_port_etc(port, &code, buffer, sizeof(buffer),
			B_RELATIVE_TIMEOUT, 5000000);
		__stop_watching_system(-1, B_WATCH_SYSTEM_TEAM_CREATION, port, -1);
		BMessage message;
		if (size < 0 || message.Unflatten(buffer) != B_OK) {
			printf("FAIL: no kernel notification arrives after the "
				"registrar restart\n");
			return 1;
		}
		printf("ok: kernel notifications arrive again\n");
	}

	printf("PASS\n");
	return 0;
}

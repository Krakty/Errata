/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for applications surviving an app_server restart.
	Tracker lost its Desktop window (and with it all Desktop icons) when the
	app_server died and the launch_daemon restarted it:
	- the Desktop window's thread was waiting for a reply from the
	  app_server that died, and waited forever, so it never handled the
	  "app_server started" message and never recreated its window;
	- windows recreated after a restart were put on the current workspace
	  only, whatever workspaces they had been on.

	Stops the app_server while a thread waits for a reply from it, kills
	it, and checks that the thread gets an error within 10 seconds, that a
	window on all workspaces is back on all workspaces once the app_server
	has been restarted, and that Tracker's Desktop window, if Tracker runs,
	is back as well.

	Run it on a system with a display. It kills the app_server.
*/


#include <Application.h>
#include <Font.h>
#include <Window.h>

#include <WindowInfo.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static team_id
app_server_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "servers/app_server") != NULL)
			return info.team;
	}
	return -1;
}


static status_t
ask_server(void*)
{
	// one of the calls Tracker's Desktop window waited in
	BFont font(be_plain_font);
	const char* string = "app_server";
	float escapements[10];
	font.GetEscapements(string, 10, escapements);
	return B_OK;
}


static team_id
tracker_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strcmp(info.args, "/boot/system/Tracker") == 0)
			return info.team;
	}
	return -1;
}


static bool
window_on_all_workspaces(const char* title, team_id team = -1)
{
	int32 count;
	int32* tokens = get_token_list(team >= 0 ? team : getpid(), &count);
	if (tokens == NULL)
		return false;
	bool found = false;
	for (int32 i = 0; i < count && !found; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		if (strcmp(info->name, title) == 0) {
			printf("window \"%s\" is on workspaces %#" B_PRIx32 "\n", title,
				info->workspaces);
			found = info->workspaces == B_ALL_WORKSPACES;
		}
		free(info);
	}
	free(tokens);
	return found;
}


static int sResult = 1;


static status_t
run_test(void*)
{
	BWindow* window = new BWindow(BRect(100, 100, 300, 200), "everywhere",
		B_TITLED_WINDOW, 0, B_ALL_WORKSPACES);
	window->Show();
	snooze(500000);

	team_id server = app_server_team();
	team_id tracker = tracker_team();
	if (tracker >= 0 && !window_on_all_workspaces("Desktop", tracker))
		tracker = -1;
	if (server < 0 || !window_on_all_workspaces("everywhere")) {
		printf("FAIL: no app_server, or the window is not set up\n");
		return 1;
	}

	// make the app_server stop answering, ask it something, then kill it
	kill(server, SIGSTOP);
	thread_id thread = spawn_thread(ask_server, "ask", B_NORMAL_PRIORITY,
		NULL);
	resume_thread(thread);
	snooze(1000000);
	kill(server, SIGKILL);
	printf("killed the app_server (team %d) while a reply was due\n",
		(int)server);

	int failures = 0;
	bigtime_t start = system_time();
	thread_info threadInfo;
	while (get_thread_info(thread, &threadInfo) == B_OK
		&& system_time() - start < 10000000) {
		snooze(100000);
	}
	if (get_thread_info(thread, &threadInfo) == B_OK) {
		printf("FAIL: the thread still waits for the dead app_server after "
			"10 s\n");
		failures++;
	} else
		printf("ok: the waiting thread got an error\n");

	// wait for the restarted app_server and for the window to come back
	// (the launch_daemon restarts a service that keeps ending after a delay
	// that doubles each time, up to a minute: allow for that, so that the
	// test can be repeated back to back)
	start = system_time();
	bool back = false;
	while (system_time() - start < 90000000) {
		snooze(500000);
		team_id restarted = app_server_team();
		if (restarted >= 0 && restarted != server
			&& window_on_all_workspaces("everywhere")) {
			back = true;
			break;
		}
	}
	if (!back) {
		printf("FAIL: the window is not back on all workspaces after the "
			"restart\n");
		failures++;
	} else
		printf("ok: the window is back on all workspaces\n");

	if (tracker >= 0) {
		start = system_time();
		while (!window_on_all_workspaces("Desktop", tracker)
			&& system_time() - start < 15000000) {
			snooze(500000);
		}
		if (!window_on_all_workspaces("Desktop", tracker)) {
			printf("FAIL: Tracker's Desktop window is not back\n");
			failures++;
		} else
			printf("ok: Tracker's Desktop window is back\n");
	} else
		printf("note: no Tracker Desktop window to check\n");

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	sResult = failures == 0 ? 0 : 1;
	return sResult;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-app-server-restart-test")
	{
	}

	virtual void ReadyToRun()
	{
		// The application's message loop has to run: it handles the
		// restart of the app_server and has its windows recreated.
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(thread);
	}

private:
	static status_t _Run(void*)
	{
		run_test(NULL);
		_exit(sResult);
		return B_OK;
	}
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	TestApplication app;
	app.Run();
	return sResult;
}

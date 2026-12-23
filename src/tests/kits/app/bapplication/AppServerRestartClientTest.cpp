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

	How long the restart takes is not what is tested: the launch_daemon
	delays the restart of a service that keeps ending, by up to a minute,
	so the test waits for the new app_server to be there, however long
	that takes (if there is none after three minutes it ends with "NOT
	RUN"). The limits are on what the application has to do from then on:
	reconnect and have its window back within 20 seconds. While it waits,
	a thread of the application asks the app_server about the windows all
	the time, as other threads of an application do: the application's
	main thread used to hang in its reconnect when that happened at the
	same moment.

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


// how long the launch_daemon may take to start the app_server again
static const bigtime_t kRestartLimit = 180000000;
// how long the application may take to have its window back, once there
// is an app_server again
static const bigtime_t kReconnectLimit = 20000000;
static const bigtime_t kTrackerLimit = 30000000;


static bool
window_on_all_workspaces(const char* title, team_id team = -1,
	bool quiet = false)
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
			if (!quiet) {
				printf("window \"%s\" is on workspaces %#" B_PRIx32 "\n",
					title, info->workspaces);
			}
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

	// Wait for the restarted app_server, asking for the windows all the
	// time. (The launch_daemon restarts a service that keeps ending after
	// a delay that doubles each time, up to a minute: this is not limited
	// to what a single restart takes, so that the test can be repeated
	// back to back.)
	start = system_time();
	team_id restarted = -1;
	while (system_time() - start < kRestartLimit) {
		restarted = app_server_team();
		if (restarted >= 0 && restarted != server)
			break;
		window_on_all_workspaces("everywhere", -1, true);
		snooze(20000);
	}
	if (restarted < 0 || restarted == server) {
		printf("NOT RUN: the app_server (team %d) was not restarted within "
			"%d s\n", (int)server, (int)(kRestartLimit / 1000000));
		printf("FAIL\n");
		return 1;
	}
	printf("the app_server was restarted (team %d) after %.1f s\n",
		(int)restarted, (system_time() - start) / 1000000.0);

	// From now on it is up to the application.
	start = system_time();
	bool back = false;
	while (system_time() - start < kReconnectLimit) {
		if (window_on_all_workspaces("everywhere", -1, true)) {
			back = true;
			break;
		}
		snooze(20000);
	}
	if (!back) {
		printf("FAIL: the window is not back on all workspaces %d s after "
			"the app_server was restarted\n",
			(int)(kReconnectLimit / 1000000));
		failures++;
	} else {
		printf("ok: the window is back on all workspaces %.1f s after the "
			"app_server was restarted\n",
			(system_time() - start) / 1000000.0);
	}

	if (tracker >= 0) {
		while (!window_on_all_workspaces("Desktop", tracker, true)
			&& system_time() - start < kTrackerLimit) {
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

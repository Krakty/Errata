/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #11342 and #12446: when the system ran
	out of ports, creating a window or a BBitmap that accepts views made the
	app_server crash. ServerWindow::Init() failed at create_port() before it
	had a Window, and the destructor dereferenced the missing Window.

	Uses up all ports but k (k = 2 to 6; with 1 left, BWindow itself
	gives up on its own port and calls the debugger), then creates a BBitmap that accepts
	views, frees the ports and checks that the app_server is still the same
	team and still draws.

	Usage: port_exhaustion_window_test
*/


#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <vector>


static team_id
app_server_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "app_server") != NULL)
			return info.team;
	}
	return -1;
}


static bool
draws()
{
	BBitmap bitmap(BRect(0, 0, 15, 15), B_RGB32, true);
	if (bitmap.InitCheck() != B_OK)
		return false;
	BView* view = new BView(bitmap.Bounds(), "view", 0, 0);
	bitmap.AddChild(view);
	bitmap.Lock();
	view->SetHighColor(0, 0, 0);
	view->FillRect(view->Bounds());
	view->Sync();
	bool ok = ((uint8*)bitmap.Bits())[5 * bitmap.BytesPerRow() + 5 * 4] == 0;
	bitmap.Unlock();
	return ok;
}


static team_id sServer;


/*!	Without a fix the client waits forever for the app_server it took down:
	notice the restart and fail.
*/
static status_t
watchdog(void*)
{
	while (true) {
		snooze(1000000);
		team_id server = app_server_team();
		if (server >= 0 && server != sServer) {
			printf("FAIL: app_server was restarted (team %d, before %d)\n",
				(int)server, (int)sServer);
			_exit(1);
		}
	}
	return B_OK;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-port-exhaustion-test");

	team_id server = app_server_team();
	sServer = server;
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL));
	int failures = 0;

	for (int keep = 2; keep <= 6; keep++) {
		std::vector<port_id> ports;
		while (true) {
			port_id port = create_port(1, "exhaust");
			if (port < 0)
				break;
			ports.push_back(port);
		}
		for (int i = 0; i < keep && !ports.empty(); i++) {
			delete_port(ports.back());
			ports.pop_back();
		}

		BBitmap* bitmap = new BBitmap(BRect(0, 0, 9, 9), B_RGB32, true);
		status_t status = bitmap->InitCheck();
		delete bitmap;

		for (size_t i = 0; i < ports.size(); i++)
			delete_port(ports[i]);

		snooze(500000);
		bool same = app_server_team() == server;
		printf("%s: %d ports left: bitmap %s, app_server %s\n",
			same ? "ok" : "FAIL", keep, strerror(status),
			same ? "still running" : "was restarted");
		if (!same) {
			failures++;
			break;
		}
	}

	bool drawing = draws();
	if (!drawing)
		failures++;
	printf("%s: drawing afterwards %s\n", drawing ? "ok" : "FAIL",
		drawing ? "works" : "is broken");
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	if (failures != 0)
		_exit(1);
	return 0;
}

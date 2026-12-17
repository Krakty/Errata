/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #7895 and #20094: a window in a stack
	that lost its border (full screen in Terminal or VLC) deleted the
	decorator that all windows of the stack share. The other windows kept
	drawing with it, and closing them crashed or froze the app_server.

	Stacks windows A, B and C, gives B no border and back, activates and
	quits the others, and checks that the app_server is still the same team
	and that C still has its tab. Without the fix the app_server crashed in
	DefaultDecorator::_DrawFrame() while it held the Desktop lock, and the
	whole display froze: a watchdog thread notices either.
*/


#include <Application.h>
#include <Window.h>

#include <WindowStack.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>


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


static team_id sServer;


static bigtime_t sLastProgress;


static status_t
watchdog(void*)
{
	while (true) {
		snooze(500000);
		if (system_time() - sLastProgress > 15000000) {
			printf("FAIL: no progress for 15 s, the app_server hangs\n");
			_exit(1);
		}
		team_id server = app_server_team();
		if (server >= 0 && server != sServer) {
			printf("FAIL: app_server was restarted (team %d, before %d)\n",
				(int)server, (int)sServer);
			_exit(1);
		}
	}
	return B_OK;
}


static BWindow*
make_window(const char* title)
{
	BWindow* window = new BWindow(BRect(100, 100, 400, 300), title,
		B_TITLED_WINDOW, B_ASYNCHRONOUS_CONTROLS);
	window->Show();
	return window;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-stacked-no-border-test");
	sServer = app_server_team();
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL));

	sLastProgress = system_time();
	for (int round = 0; round < 10; round++) {
		BWindow* a = make_window("A");
		BWindow* b = make_window("B");
		BWindow* c = make_window("C");
		snooze(200000);

		BWindowStack stack(a);
		stack.AddWindow(b);
		stack.AddWindow(c);
		snooze(200000);

		b->Lock();
		b->SetLook(B_NO_BORDER_WINDOW_LOOK);
		b->MoveTo(0, 0);
		b->ResizeTo(800, 600);
		b->Unlock();
		snooze(200000);

		b->Lock();
		b->SetLook(B_TITLED_WINDOW_LOOK);
		b->ResizeTo(300, 200);
		b->Unlock();
		snooze(200000);

		a->Activate();
		snooze(100000);
		c->Activate();
		snooze(100000);

		a->Lock();
		a->Quit();
		snooze(200000);

		BRect frame = c->DecoratorFrame();
		bool tab = frame.Height() > c->Frame().Height() + 10;

		b->Lock();
		b->Quit();
		c->Lock();
		c->Quit();
		snooze(200000);

		sLastProgress = system_time();
		printf("round %d: C %s a tab\n", round, tab ? "has" : "lost");
		if (!tab) {
			printf("FAIL\n");
			_exit(1);
		}
	}

	printf("PASS: the app_server survived 10 rounds\n");
	_exit(0);
}

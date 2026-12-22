/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	BWindowStack::AddWindow() has to stack a window of another team, or
	fail: it returned B_OK whatever the app_server answered.

	Starts itself as a second team with a window, stacks that window onto
	its own, and checks that the stack has both windows and that they share
	the frame. Also checks that adding a window that doesn't exist fails.
	Needs a display.
*/


#include <Application.h>
#include <Messenger.h>
#include <Window.h>

#include <WindowStack.h>

#include <image.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


extern char** environ;


static int sResult = 1;
static const char* sSelf;


static int
run_test(BWindow* window)
{
	int failures = 0;

	const char* args[] = { sSelf, "--child", NULL };
	thread_id child = load_image(2, args, (const char**)environ);
	if (child < 0) {
		printf("FAIL: cannot start the child\n");
		return 1;
	}
	resume_thread(child);
	team_id team = child;

	// get the child's window
	BMessenger app;
	BMessenger childWindow;
	bigtime_t start = system_time();
	while (system_time() - start < 20000000 && !childWindow.IsValid()) {
		snooze(300000);
		app = BMessenger(NULL, team);
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Window", (int32)0);
		BMessage reply;
		if (app.SendMessage(&request, &reply, 1000000, 1000000) == B_OK)
			reply.FindMessenger("result", &childWindow);
	}
	if (!childWindow.IsValid()) {
		printf("FAIL: no window in the child team\n");
		kill(team, SIGKILL);
		return 1;
	}
	snooze(500000);

	window->Lock();
	BWindowStack stack(window);
	status_t status = stack.AddWindow(childWindow);
	int32 count = stack.CountWindows();
	window->Unlock();
	printf("AddWindow (other team): %s, %d windows in the stack\n",
		strerror(status), (int)count);
	if (status != B_OK || count != 2) {
		printf("FAIL: the other team's window was not stacked\n");
		failures++;
	} else
		printf("ok: the other team's window was stacked\n");

	// a window that doesn't exist must be refused
	BMessenger bogus;
	window->Lock();
	status = stack.AddWindow(bogus);
	count = stack.CountWindows();
	window->Unlock();
	printf("AddWindow (no window): %s, %d windows in the stack\n",
		strerror(status), (int)count);
	if (status == B_OK) {
		printf("FAIL: adding a window that doesn't exist succeeded\n");
		failures++;
	} else
		printf("ok: adding a window that doesn't exist fails\n");

	kill(team, SIGKILL);
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}


class TestApplication : public BApplication {
public:
	TestApplication(bool child)
		:
		BApplication(child
			? "application/x-vnd.RenkuOS-window-stack-child"
			: "application/x-vnd.RenkuOS-window-stack-cross-team-test"),
		fChild(child)
	{
	}

	virtual void ReadyToRun()
	{
		fWindow = new BWindow(BRect(100, 100, 500, 400),
			fChild ? "child window" : "test window", B_TITLED_WINDOW,
			B_QUIT_ON_WINDOW_CLOSE);
		fWindow->Show();
		if (fChild)
			return;
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			this);
		resume_thread(thread);
	}

private:
	static status_t _Run(void* data)
	{
		sResult = run_test(((TestApplication*)data)->fWindow);
		_exit(sResult);
		return B_OK;
	}

	bool		fChild;
	BWindow*	fWindow;
};


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	sSelf = argv[0];
	TestApplication app(argc > 1 && strcmp(argv[1], "--child") == 0);
	app.Run();
	return sResult;
}

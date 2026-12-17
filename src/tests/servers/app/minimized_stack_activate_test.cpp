/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #9246: selecting a window of a
	minimized window stack in Deskbar (or Twitcher) restored the stack,
	but left the window that was in front before in front, instead of the
	selected one.

	Stacks two windows with "first" in front, minimizes the stack, brings
	"second" to the front the way Deskbar does, and checks that "second"
	is active and in front. Needs a display.
*/


#include <Application.h>
#include <Window.h>

#include <WindowInfo.h>
#include <WindowStack.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static int sResult = 1;


static int32
server_token(BWindow* window)
{
	// the token Deskbar uses for the window: find it by title
	int32 count;
	int32* tokens = get_token_list(getpid(), &count);
	int32 token = -1;
	for (int32 i = 0; tokens != NULL && i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		if (strcmp(info->name, window->Title()) == 0)
			token = info->server_token;
		free(info);
	}
	free(tokens);
	return token;
}


static bool
is_hidden(BWindow* window)
{
	window->Lock();
	bool hidden = window->IsMinimized() || window->IsHidden();
	window->Unlock();
	return hidden;
}


static int
run_test(BWindow* first, BWindow* second)
{
	first->Lock();
	BWindowStack stack(first);
	status_t status = stack.AddWindow(second);
	first->Unlock();
	if (status != B_OK) {
		printf("FAIL: cannot stack the windows: %s\n", strerror(status));
		return 1;
	}
	snooze(500000);
	first->Activate();
	snooze(500000);

	// minimize the stack through its front window
	first->Minimize(true);
	snooze(1000000);

	// Deskbar: bring the second window to the front
	int32 token = server_token(second);
	if (token < 0) {
		printf("FAIL: no token for the second window\n");
		return 1;
	}
	do_window_action(token, B_BRING_TO_FRONT, BRect(), false);
	snooze(1500000);

	second->Lock();
	bool secondActive = second->IsActive();
	second->Unlock();
	first->Lock();
	bool firstActive = first->IsActive();
	first->Unlock();
	printf("first: %s, second: %s\n", firstActive ? "active" : "inactive",
		secondActive ? "active" : "inactive");

	int32 count = 0;
	int32* tokens = get_token_list(-1, &count);
	// the front-most visible window of the screen
	const char* front = "none";
	char frontName[256] = "none";
	for (int32 i = 0; tokens != NULL && i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		bool candidate = info->team == getpid() && !info->is_mini
			&& info->show_hide_level <= 0;
		if (candidate && strcmp(frontName, "none") == 0)
			strlcpy(frontName, info->name, sizeof(frontName));
		free(info);
	}
	free(tokens);
	front = frontName;
	printf("front window of this team: %s\n", front);

	if (is_hidden(second)) {
		printf("FAIL: the second window is still minimized\n");
		return 1;
	}
	if (!secondActive || strcmp(front, second->Title()) != 0) {
		printf("FAIL: the second window is not in front of its stack\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-minimized-stack-test")
	{
	}

	virtual void ReadyToRun()
	{
		fFirst = new BWindow(BRect(100, 100, 500, 400), "first",
			B_TITLED_WINDOW, 0);
		fSecond = new BWindow(BRect(100, 100, 500, 400), "second",
			B_TITLED_WINDOW, 0);
		fFirst->Show();
		fSecond->Show();
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			this);
		resume_thread(thread);
	}

private:
	static status_t _Run(void* data)
	{
		TestApplication* app = (TestApplication*)data;
		sResult = run_test(app->fFirst, app->fSecond);
		_exit(sResult);
		return B_OK;
	}

	BWindow*	fFirst;
	BWindow*	fSecond;
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	TestApplication app;
	app.Run();
	return sResult;
}

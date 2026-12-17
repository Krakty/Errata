/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #16284: a scripting message addressed to
	a window whose message loop never started (created, never shown) was
	forwarded to the window's port and never answered, so the sender waited
	forever.

	The application has one shown and one unstarted window. A helper thread
	asks for the "Title" of each window by index and by name, with a reply
	timeout. Each request must get a reply: the title of the running window,
	an error for the unstarted one.
*/


#include <Application.h>
#include <Messenger.h>
#include <OS.h>
#include <PropertyInfo.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>


static int sFailures = 0;


static void
ask(const char* what, BMessage& request, bool expectTitle,
	const char* expectedTitle)
{
	BMessenger app(be_app);
	BMessage reply;
	bigtime_t start = system_time();
	status_t status = app.SendMessage(&request, &reply, 5000000, 5000000);
	bigtime_t elapsed = system_time() - start;

	if (status != B_OK) {
		printf("FAIL: %s: no reply after %" B_PRIdBIGTIME " ms (%s)\n", what,
			elapsed / 1000, strerror(status));
		sFailures++;
		return;
	}

	const char* title;
	bool gotTitle = reply.FindString("result", &title) == B_OK;
	if (expectTitle && (!gotTitle || strcmp(title, expectedTitle) != 0)) {
		printf("FAIL: %s: expected title \"%s\"\n", what, expectedTitle);
		reply.PrintToStream();
		sFailures++;
		return;
	}
	if (!expectTitle && gotTitle) {
		printf("FAIL: %s: an unstarted window answered\n", what);
		sFailures++;
		return;
	}
	printf("ok: %s (%" B_PRIdBIGTIME " ms, what 0x%08" B_PRIx32 ")\n", what,
		elapsed / 1000, reply.what);
}


static status_t
tester(void*)
{
	// Window 0 is the running one, window 1 was never started.
	BMessage byIndex0(B_GET_PROPERTY);
	byIndex0.AddSpecifier("Title");
	byIndex0.AddSpecifier("Window", (int32)0);
	ask("Title of Window 0", byIndex0, true, "running");

	BMessage byIndex1(B_GET_PROPERTY);
	byIndex1.AddSpecifier("Title");
	byIndex1.AddSpecifier("Window", (int32)1);
	ask("Title of Window 1", byIndex1, false, NULL);

	BMessage byName(B_GET_PROPERTY);
	byName.AddSpecifier("Title");
	byName.AddSpecifier("Window", "unstarted");
	ask("Title of Window \"unstarted\"", byName, false, NULL);

	BMessage byNameRunning(B_GET_PROPERTY);
	byNameRunning.AddSpecifier("Title");
	byNameRunning.AddSpecifier("Window", "running");
	ask("Title of Window \"running\"", byNameRunning, true, "running");

	be_app->PostMessage(B_QUIT_REQUESTED);
	return B_OK;
}


class TestApp : public BApplication {
public:
	TestApp()
		:
		BApplication("application/x-vnd.RenkuOS-scripting-unstarted-test")
	{
	}

	virtual void ReadyToRun()
	{
		BWindow* running = new BWindow(BRect(50, 50, 250, 150), "running",
			B_TITLED_WINDOW, 0);
		running->Show();
		fUnstarted = new BWindow(BRect(300, 50, 500, 150), "unstarted",
			B_TITLED_WINDOW, 0);

		resume_thread(spawn_thread(tester, "tester", B_NORMAL_PRIORITY, NULL));
	}

	virtual bool QuitRequested()
	{
		// The unstarted window has no thread to quit it.
		if (fUnstarted->Lock())
			fUnstarted->Quit();
		return true;
	}

private:
	BWindow*	fUnstarted;
};


int
main()
{
	TestApp app;
	app.Run();
	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

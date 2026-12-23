/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #18655: "screenshot --window" captured the frontmost window of the
 * active application, not its active window. With focus follows mouse, the
 * active window need not be in front.
 *
 * The test opens a window and a floating window in front of it, and activates
 * the one behind (as focus follows mouse could), then runs
 *	<screenshot> --silent --window <file>
 * and compares the size of the picture with the two windows.
 *
 * Usage: ScreenshotActiveWindowTest [screenshot binary]
 */


#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <String.h>
#include <TranslationUtils.h>
#include <Window.h>


static const char* sScreenshot;
static int sResult = 2;


static status_t
run_test(void*)
{
	BWindow* front = new BWindow(BRect(100, 100, 499, 399), "front",
		B_TITLED_WINDOW_LOOK, B_FLOATING_APP_WINDOW_FEEL,
		B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS);
	BWindow* active = new BWindow(BRect(300, 200, 549, 349), "active",
		B_TITLED_WINDOW, B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS);
	active->Show();
	front->Show();
	snooze(500000);
	active->Activate();
	snooze(500000);

	active->Lock();
	bool isActive = active->IsActive();
	active->Unlock();
	printf("window \"active\" is active: %s\n", isActive ? "yes" : "no");

	BString path;
	path.SetToFormat("/tmp/screenshot_active_window_%" B_PRId32 ".png",
		find_thread(NULL));
	BString command;
	command.SetToFormat("'%s' --silent --window '%s'", sScreenshot,
		path.String());
	int status = system(command.String());

	BBitmap* picture = BTranslationUtils::GetBitmap(path.String());
	unlink(path.String());

	front->Lock();
	front->Quit();
	active->Lock();
	active->Quit();

	if (status != 0 || picture == NULL) {
		printf("FAIL: no picture (\"%s\" returned %d)\n", command.String(),
			status);
		return B_OK;
	}
	BRect bounds = picture->Bounds();
	delete picture;

	printf("captured %gx%g, \"front\" is 400x300, \"active\" is 250x150\n",
		bounds.Width() + 1, bounds.Height() + 1);
	if (!isActive) {
		printf("FAIL: setup, the window behind is not active\n");
		return B_OK;
	}
	if (bounds.Width() + 1 == 250 && bounds.Height() + 1 == 150) {
		printf("PASS\n");
		sResult = 0;
	} else {
		printf("FAIL: not the active window\n");
		sResult = 1;
	}
	return B_OK;
}


static status_t
test_thread(void*)
{
	run_test(NULL);

	// only now: main() returns sResult as soon as the application quits
	be_app->PostMessage(B_QUIT_REQUESTED);
	return B_OK;
}


class TestApp : public BApplication {
public:
	TestApp()
		:
		BApplication("application/x-vnd.Haiku-ScreenshotActiveWindowTest")
	{
	}

	virtual void ReadyToRun()
	{
		// the application must answer the screenshot tool's scripting
		// requests while the test waits for it
		resume_thread(spawn_thread(test_thread, "test", B_NORMAL_PRIORITY,
			NULL));
	}
};


int
main(int argc, char** argv)
{
	sScreenshot = argc > 1 ? argv[1] : "/bin/screenshot";
	TestApp app;
	app.Run();
	return sResult;
}

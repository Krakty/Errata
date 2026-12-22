/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	A test application for the shutdown process: it shows a window and
	crashes when it is asked to quit.
*/


#include <Application.h>
#include <Window.h>


class CrashOnQuitApp : public BApplication {
public:
	CrashOnQuitApp()
		:
		BApplication("application/x-vnd.haiku.crash-on-quit")
	{
	}

	virtual void ReadyToRun()
	{
		BWindow* window = new BWindow(BRect(100, 100, 300, 200),
			"crash_on_quit", B_TITLED_WINDOW, 0);
		window->Show();
	}

	virtual bool QuitRequested()
	{
		*(volatile int*)NULL = 1;
		return true;
	}
};


int
main()
{
	CrashOnQuitApp app;
	app.Run();
	return 0;
}

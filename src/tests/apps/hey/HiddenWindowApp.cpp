/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Target for hey_hidden_window_test.sh (ticket #15364): an application
	with one shown window and one window that is never shown. The hidden
	window does not run its message loop, so scripting messages to it are
	never answered.
*/


#include <Application.h>
#include <Window.h>


class HiddenWindowApp : public BApplication {
public:
	HiddenWindowApp()
		:
		BApplication("application/x-vnd.Haiku-HiddenWindowApp")
	{
	}

	virtual void ReadyToRun()
	{
		BWindow* shown = new BWindow(BRect(100, 100, 300, 200),
			"Shown window", B_TITLED_WINDOW, B_QUIT_ON_WINDOW_CLOSE);
		shown->Show();

		// created, but never shown: its looper never runs
		new BWindow(BRect(100, 300, 300, 400), "Hidden window",
			B_TITLED_WINDOW, 0);
	}
};


int
main()
{
	HiddenWindowApp app;
	app.Run();
	return 0;
}

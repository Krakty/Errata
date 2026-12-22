/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #20264: a BColorControl grew every time
	the screen switched to or from B_CMAP8, because it scaled its already
	font-scaled cell size by the font size once more.

	Sends the control the B_SCREEN_CHANGED messages of several colour space
	switches and checks that its size and cell size stay put.
*/


#include <Application.h>
#include <ColorControl.h>
#include <GraphicsDefs.h>
#include <Window.h>

#include <stdio.h>


static void
screen_changed(BWindow* window, BColorControl* control, color_space mode)
{
	BMessage message(B_SCREEN_CHANGED);
	message.AddRect("frame", BRect(0, 0, 1023, 767));
	message.AddInt32("mode", mode);
	window->PostMessage(&message, control);
	snooze(200000);
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-color-control-screen-test");

	BWindow* window = new BWindow(BRect(100, 100, 600, 400), "colors",
		B_TITLED_WINDOW, 0);
	BColorControl* control = new BColorControl(BPoint(10, 10),
		B_CELLS_32x8, 8, "color");
	control->SetFontSize(24);
		// twice the default size, so that the cells scale
	window->AddChild(control);
	window->Show();

	// whatever the first switch does, the ones after it must not change it
	screen_changed(window, control, B_CMAP8);
	window->Lock();
	BRect bounds = control->Bounds();
	float cellSize = control->CellSize();
	window->Unlock();

	int failures = 0;
	for (int i = 0; i < 4; i++) {
		screen_changed(window, control, B_CMAP8);
			// the screen stays B_RGB32, so each of these is a switch

		window->Lock();
		BRect now = control->Bounds();
		float nowCellSize = control->CellSize();
		window->Unlock();

		bool ok = now == bounds && nowCellSize == cellSize;
		printf("%s: switch %d: %g x %g, cell size %g (was %g x %g, %g)\n",
			ok ? "ok" : "FAIL", i + 2, now.Width(), now.Height(), nowCellSize,
			bounds.Width(), bounds.Height(), cellSize);
		if (!ok)
			failures++;
	}

	window->Lock();
	window->Quit();
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

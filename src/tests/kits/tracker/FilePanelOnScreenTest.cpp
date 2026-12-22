/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #20442 and #20412: a file panel
	restored the frame it was saved with even when that was larger than the
	screen, so its buttons could end up out of reach.

	The test makes an open panel larger than the screen, lets it save its
	state, opens a new one and checks that it fits on the screen.
*/


#include <stdio.h>

#include <Application.h>
#include <FilePanel.h>
#include <Screen.h>
#include <Window.h>


static BRect
panel_frame(BFilePanel* panel)
{
	BWindow* window = panel->Window();
	BRect frame;
	if (window->Lock()) {
		frame = window->Frame();
		window->Unlock();
	}
	return frame;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-FilePanelOnScreenTest");

	BRect screen = BScreen().Frame();
	printf("screen: %g x %g\n", screen.Width() + 1, screen.Height() + 1);

	BFilePanel* panel = new BFilePanel(B_OPEN_PANEL);
	panel->Show();
	snooze(500000);
	BWindow* window = panel->Window();
	if (window->Lock()) {
		window->MoveTo(50, 50);
		window->ResizeTo(screen.Width() + 600, screen.Height() + 600);
		window->Unlock();
	}
	BRect frame = panel_frame(panel);
	printf("first panel: (%g, %g) - (%g, %g)\n", frame.left, frame.top,
		frame.right, frame.bottom);
	panel->Hide();
	snooze(200000);
	delete panel;
		// saves the panel's state

	panel = new BFilePanel(B_OPEN_PANEL);
	panel->Show();
	snooze(500000);
	frame = panel_frame(panel);
	printf("second panel: (%g, %g) - (%g, %g)\n", frame.left, frame.top,
		frame.right, frame.bottom);
	bool fits = screen.Contains(frame);
	printf("  %s: the new panel is on the screen\n", fits ? "ok  " : "FAIL");

	// Leave a sane size behind for the next user of the panel settings.
	if (window = panel->Window(), window->Lock()) {
		window->MoveTo(80, 80);
		window->ResizeTo(500, 300);
		window->Unlock();
	}
	panel->Hide();
	delete panel;

	printf("%d failure(s)\n", fits ? 0 : 1);
	return fits ? 0 : 1;
}

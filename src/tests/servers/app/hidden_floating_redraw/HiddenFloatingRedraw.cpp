/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A floating subset window that its application has hidden must stay off
	screen and must not cause redraws when the front window changes.

	Ticket #14725: after HaikuDepot's screenshot window (a floating subset
	window that is hidden instead of closed) had been shown once, the region
	of the main window it had covered flickered whenever the user switched
	to another application and back: app_server "showed" and "hid" the
	hidden window on every front window change and marked its stale visible
	region dirty.

	The test shows and hides a floating subset window over the main window,
	then makes another window (not in the subset) and the main window front
	in turn, and counts the main window's redraws of the region the floating
	window covered. It prints PASS and exits 0 when there were none.
*/


#include <Application.h>
#include <Region.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>


static const BRect kMainFrame(100, 100, 500, 400);
static const BRect kFloatingFrame(200, 200, 360, 320);
	// inside the main window's content area
static const BRect kOtherFrame(700, 100, 900, 300);
	// overlaps neither


class CountingView : public BView {
public:
	CountingView(BRect frame, BRect watched)
		:
		BView(frame, "counting", B_FOLLOW_ALL, B_WILL_DRAW),
		fWatched(watched),
		fCount(0)
	{
		SetViewColor(B_TRANSPARENT_COLOR);
	}

	virtual void Draw(BRect updateRect)
	{
		SetHighColor(200, 220, 240);
		FillRect(updateRect);
		if (updateRect.Intersects(fWatched))
			atomic_add(&fCount, 1);
	}

	int32 Count() { return atomic_get(&fCount); }
	void Reset() { atomic_set(&fCount, 0); }

private:
	BRect	fWatched;
	int32	fCount;
};


static void
sync_window(BWindow* window)
{
	// wait until app_server processed everything the window sent
	if (window->Lock()) {
		window->Sync();
		window->Unlock();
	}
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-HiddenFloatingRedraw");

	BWindow* mainWindow = new BWindow(kMainFrame, "Main", B_TITLED_WINDOW,
		B_NOT_RESIZABLE | B_QUIT_ON_WINDOW_CLOSE);
	BRect watched = kFloatingFrame.OffsetByCopy(-kMainFrame.LeftTop());
	CountingView* view = new CountingView(mainWindow->Bounds(), watched);
	mainWindow->AddChild(view);

	BWindow* floating = new BWindow(kFloatingFrame, "Floating",
		B_FLOATING_WINDOW_LOOK, B_FLOATING_SUBSET_WINDOW_FEEL, 0);
	floating->AddToSubset(mainWindow);

	BWindow* other = new BWindow(kOtherFrame, "Other", B_TITLED_WINDOW, 0);

	other->Show();
	mainWindow->Show();
	snooze(500000);
	mainWindow->Activate();
	floating->Show();
	snooze(500000);
	sync_window(floating);

	// hide it, as HaikuDepot's ScreenshotWindow::QuitRequested() does
	if (floating->Lock()) {
		floating->Hide();
		floating->Unlock();
	}
	snooze(500000);
	sync_window(mainWindow);
	view->Reset();

	const int kSwitches = 6;
	for (int i = 0; i < kSwitches; i++) {
		BWindow* front = (i % 2) == 0 ? other : mainWindow;
		if (front->Lock()) {
			front->Activate();
			front->Unlock();
		}
		snooze(300000);
		sync_window(mainWindow);
	}
	snooze(300000);

	int32 redraws = view->Count();
	bool floatingHidden = false;
	if (floating->Lock()) {
		floatingHidden = floating->IsHidden();
		floating->Unlock();
	}

	printf("%d front window changes, redraws of the region the hidden "
		"floating window covered: %" B_PRId32 ", floating window hidden: "
		"%s\n", kSwitches, redraws, floatingHidden ? "yes" : "no");

	bool pass = redraws == 0 && floatingHidden;
	printf("%s\n", pass ? "PASS" : "FAIL");

	if (floating->Lock())
		floating->Quit();
	if (other->Lock())
		other->Quit();
	if (mainWindow->Lock())
		mainWindow->Quit();
	return pass ? 0 : 1;
}

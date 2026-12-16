// SPDX-License-Identifier: MIT

#include <stdio.h>

#include <Application.h>
#include <Bitmap.h>
#include <InterfaceDefs.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>


static const rgb_color kRed = { 217, 35, 49, 255 };
static const rgb_color kBlue = { 25, 67, 201, 255 };
static const rgb_color kGreen = { 44, 183, 72, 255 };


static BWindow*
open_window(BRect frame, rgb_color color)
{
	BWindow* window = new BWindow(frame, "Composition test",
		B_NO_BORDER_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, B_ASYNCHRONOUS_CONTROLS);
	BView* view = new BView(window->Bounds(), "surface", B_FOLLOW_ALL,
		B_WILL_DRAW);
	view->SetViewColor(color);
	window->AddChild(view);
	window->Show();
	return window;
}


static bool
check_pixel(const char* step, int32 x, int32 y, rgb_color expected)
{
	BScreen screen;
	BRect frame(x, y, x + 1, y + 1);
	BBitmap sample(BRect(0, 0, 1, 1), B_RGB32);
	if (sample.InitCheck() != B_OK)
		return false;

	// Window messages and display updates are asynchronous.
	bigtime_t deadline = system_time() + 1000000;
	do {
		snooze(20000);
		if (screen.ReadBitmap(&sample, false, &frame) != B_OK)
			break;
		const uint8* pixel = (const uint8*)sample.Bits();
		if (pixel[0] == expected.blue && pixel[1] == expected.green
			&& pixel[2] == expected.red) {
			printf("%s passed\n", step);
			return true;
		}
	} while (system_time() < deadline);

	fprintf(stderr, "%s failed at (%" B_PRId32 ", %" B_PRId32 ")\n",
		step, x, y);
	return false;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-CompositorWindowTest");
	BWindow* back = open_window(BRect(100, 100, 599, 399), kRed);
	bool pass = check_pixel("initial draw", 180, 180, kRed);
	BWindow* front = open_window(BRect(150, 150, 249, 249), kBlue);
	pass &= check_pixel("cover", 180, 180, kBlue);

	back->Lock();
	BView* view = back->ChildAt(0);
	view->SetHighColor(kGreen);
	view->FillRect(BRect(70, 70, 89, 89));
	view->Sync();
	back->Unlock();
	pass &= check_pixel("occluded write", 180, 180, kBlue);

	front->Lock();
	front->MoveTo(300, 150);
	front->Unlock();
	pass &= check_pixel("reveal", 180, 180, kGreen);
	pass &= check_pixel("move", 315, 180, kBlue);
	front->Lock();
	front->ResizeTo(219, 159);
	front->Unlock();
	pass &= check_pixel("grow", 490, 280, kBlue);
	front->Lock();
	front->ResizeTo(99, 99);
	front->Unlock();
	pass &= check_pixel("shrink", 490, 280, kRed);

	front->Lock();
	front->Minimize(true);
	front->Unlock();
	pass &= check_pixel("minimize", 315, 180, kRed);
	front->Lock();
	front->Minimize(false);
	front->Unlock();
	pass &= check_pixel("restore", 315, 180, kBlue);

	BRect originalFrame = BScreen().Frame();
	int32 workspace = current_workspace();
	if (count_workspaces() > 1) {
		int32 other = (workspace + 1) % count_workspaces();
		activate_workspace(other);
		snooze(300000);
		pass &= current_workspace() == other;
		// Workspaces may have different modes, but the second scanout
		// page and its extra row must never appear in a visible mode.
		display_mode mode;
		if (BScreen().GetMode(&mode) != B_OK
			|| mode.virtual_height == 2 * mode.timing.v_display + 1) {
			fprintf(stderr, "invalid workspace display mode\n");
			pass = false;
		}
		activate_workspace(workspace);
		snooze(300000);
		pass &= current_workspace() == workspace;
		pass &= BScreen().Frame() == originalFrame;
		pass &= check_pixel("workspace return", 315, 180, kBlue);
	}

	front->Lock();
	front->Quit();
	pass &= check_pixel("close", 315, 180, kRed);
	back->Lock();
	back->Quit();
	return pass ? 0 : 1;
}

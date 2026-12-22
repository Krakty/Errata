/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku ticket #16613: "Remove from tray" of AutoRaise crashed Deskbar.

	The AutoRaise replicant spawns a "fronter" thread whenever the mouse
	enters another window; the thread waits for the raise delay and then
	brings the window to the front. Its code lives in the AutoRaise image.
	When the replicant was removed, its destructor did not wait for the
	fronter, Deskbar unloaded the image, and the fronter woke up in unmapped
	code.

	This test does what Deskbar does: it loads the AutoRaise image as an
	add-on, adds its replicant view to a window, moves the mouse into another
	window so that a fronter is started, removes and deletes the view and
	unloads the image at once, and then waits for longer than the raise
	delay. Before the fix the test team crashes; after it the test prints
	PASS and returns 0.

	It runs on the desktop of a test guest: it moves the mouse and enables
	AutoRaise in the user's AutoRaise settings.

	Usage: AutoRaiseRemoveTest [<AutoRaise binary>]
*/


#include <Application.h>
#include <Messenger.h>
#include <OS.h>
#include <View.h>
#include <Window.h>
#include <WindowScreen.h>

#include <image.h>
#include <stdio.h>


static const uint32 kMsgSetActive = 'arSA';
	// MSG_SET_ACTIVE in src/apps/autoraise/common.h
static const bigtime_t kRaiseDelay = 500000;
	// AutoRaise's default; the test waits for several times that


typedef BView* (*instantiate_function)(float maxWidth, float maxHeight);


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "/boot/system/apps/AutoRaise";

	BApplication app("application/x-vnd.Haiku-AutoRaiseRemoveTest");

	image_id image = load_add_on(path);
	if (image < 0) {
		printf("FAIL could not load %s: %s\n", path, strerror(image));
		return 1;
	}

	instantiate_function instantiate;
	if (get_image_symbol(image, "instantiate_deskbar_item",
			B_SYMBOL_TYPE_TEXT, (void**)&instantiate) != B_OK) {
		printf("FAIL %s has no instantiate_deskbar_item()\n", path);
		return 1;
	}

	// The window the mouse will enter.
	BWindow* target = new BWindow(BRect(100, 100, 500, 400),
		"AutoRaiseRemoveTest target", B_TITLED_WINDOW, 0);
	target->Show();

	// The window holding the replicant, as Deskbar's does.
	BWindow* tray = new BWindow(BRect(600, 100, 700, 150),
		"AutoRaiseRemoveTest tray", B_TITLED_WINDOW, 0);
	BView* view = instantiate(16, 16);
	if (view == NULL) {
		printf("FAIL instantiate_deskbar_item() returned NULL\n");
		return 1;
	}
	tray->Lock();
	tray->AddChild(view);
	tray->Unlock();
	tray->Show();

	BMessenger(view).SendMessage(kMsgSetActive);
	snooze(300000);

	for (int round = 0; round < 3; round++) {
		// Move into the tray window and then into the target window: the
		// poller starts a fronter for the window under the mouse.
		set_mouse_position(650, 130);
		snooze(400000);
		set_mouse_position(300, 250);
		snooze(300000);
	}

	// Remove the replicant while the last fronter is still waiting, and
	// unload its code, as Deskbar does on "Remove from tray".
	tray->Lock();
	view->RemoveSelf();
	delete view;
	tray->Unlock();
	status_t status = unload_add_on(image);
	printf("replicant removed, image unloaded (%s)\n", strerror(status));

	// A fronter left running crashes this team here.
	snooze(4 * kRaiseDelay);

	printf("PASS: still alive %g s after removing the replicant\n",
		4 * kRaiseDelay / 1e6);

	tray->Lock();
	tray->Quit();
	target->Lock();
	target->Quit();
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #13110: Ctrl+I produces a tab byte, and
	BWindow took it for Ctrl+Tab and started the Deskbar's switcher instead
	of passing the key to the focus view (vim's Ctrl+I in Terminal).

	Sends Ctrl+I to a window as the input_server would and checks that the
	focus view gets it.
*/


#include <Application.h>
#include <Messenger.h>
#include <View.h>
#include <Window.h>

#include <MessengerPrivate.h>
#include <TokenSpace.h>

#include <stdio.h>


static const int32 kKeyI = 0x2e;
	// the I key on the US keymap


class KeyView : public BView {
public:
	KeyView()
		:
		BView(BRect(0, 0, 100, 100), "keys", B_FOLLOW_ALL, B_NAVIGABLE),
		fGotCtrlI(false)
	{
	}

	virtual void KeyDown(const char* bytes, int32 numBytes)
	{
		BMessage* message = Window()->CurrentMessage();
		int32 key = message->GetInt32("key", 0);
		if (bytes[0] == B_TAB && key == kKeyI)
			fGotCtrlI = true;
		BView::KeyDown(bytes, numBytes);
	}

	bool fGotCtrlI;
};


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-ctrl-tab-shortcut-test");

	BWindow* window = new BWindow(BRect(100, 100, 300, 300), "keys",
		B_TITLED_WINDOW, 0);
	KeyView* view = new KeyView();
	window->AddChild(view);
	window->Show();

	window->Lock();
	view->MakeFocus(true);
	window->Unlock();

	BMessage keyDown(B_KEY_DOWN);
	keyDown.AddInt64("when", system_time());
	keyDown.AddInt32("modifiers", B_CONTROL_KEY | B_LEFT_CONTROL_KEY);
	keyDown.AddInt32("key", kKeyI);
	keyDown.AddInt32("raw_char", 'i');
	keyDown.AddInt8("byte", B_TAB);
	keyDown.AddString("bytes", "\t");
	// Address the window's preferred handler (its focus view), as the
	// app_server does for a real key press; only such messages go through
	// the window's shortcut handling.
	BMessenger windowMessenger(window);
	BMessenger focus;
	BMessenger::Private(focus).SetTo(be_app->Team(),
		BMessenger::Private(windowMessenger).Port(), B_PREFERRED_TOKEN);
	focus.SendMessage(&keyDown);

	snooze(500000);
	window->Lock();
	bool got = view->fGotCtrlI;
	window->Quit();

	printf("%s: Ctrl+I %s the focus view\n", got ? "PASS" : "FAIL",
		got ? "reached" : "did not reach");
	return got ? 0 : 1;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks the keyboard shortcuts of "Increase size" and "Decrease size".

	"Increase size" has the shortcut Command-'+'. Where '+' needs Shift, as
	on a US keyboard (Shift-'='), the key event of Command-Shift-'=' carries
	'=' (with Command down the keymap gives the unshifted character) and
	Command and Shift as modifiers. Window shortcuts only match their exact
	modifiers, and WebPositive only added Command-'=' for these keyboards: so
	Command-Shift-'=', what "Command-'+'" means to the user, did not zoom in,
	while Command-'=' and Command with the keypad '+' did. This came up while
	testing Haiku ticket #17270.

	Runs WebPositive in this team (see InProcessBrowser.h), posts key down
	events to the browser window built with the current keymap as the
	input_server builds them, and counts the zoom messages the window
	receives.
*/


#include <InterfaceDefs.h>
#include <Keymap.h>
#include <MessageFilter.h>

#include "InProcessBrowser.h"


static const uint32 kZoomIn = 'zfin';
static const uint32 kZoomOut = 'zfdc';

static int32 sZoomIn = 0;
static int32 sZoomOut = 0;


static filter_result
CountZoomMessages(BMessage* message, BHandler** target, BMessageFilter* filter)
{
	if (message->what == kZoomIn)
		atomic_add(&sZoomIn, 1);
	else if (message->what == kZoomOut)
		atomic_add(&sZoomOut, 1);
	return B_DISPATCH_MESSAGE;
}


static BKeymap sKeymap;


static BString
Chars(uint32 key, uint32 modifiers)
{
	char* chars = NULL;
	int32 numBytes = 0;
	sKeymap.GetChars(key, modifiers, 0, &chars, &numBytes);
	BString string;
	if (chars != NULL)
		string.SetTo(chars, numBytes);
	delete[] chars;
	return string;
}


//! Returns the first key that gives \a chars with \a modifiers, or -1.
static int32
KeyFor(const char* chars, uint32 modifiers)
{
	for (uint32 key = 1; key < 128; key++) {
		if (Chars(key, modifiers) == chars)
			return key;
	}
	return -1;
}


//! Posts the key down and up events of \a key, as the input_server does.
static void
PressKey(BrowserWindow* window, uint32 key, uint32 modifiers)
{
	BString bytes = Chars(key, modifiers);
	BString raw = Chars(key, 0);
	if (raw.Length() == 0)
		raw = bytes;

	for (int32 down = 1; down >= 0; down--) {
		BMessage message(down ? B_KEY_DOWN : B_KEY_UP);
		message.AddInt64("when", system_time());
		message.AddInt32("key", key);
		message.AddInt32("modifiers", modifiers);
		for (int32 i = 0; i < bytes.Length(); i++)
			message.AddInt8("byte", bytes[i]);
		message.AddString("bytes", bytes);
		message.AddInt32("raw_char", (uint8)raw[0] & 0x7f);
		window->PostMessage(&message, (BHandler*)NULL);
			// to the preferred handler (the focus view), as input events go
	}
}


static void
CheckKey(BrowserWindow* window, const char* name, int32 key,
	uint32 modifiers, int32 expectedIn, int32 expectedOut)
{
	if (key < 0) {
		printf("SKIP: %s: no such key in this keymap\n", name);
		return;
	}
	atomic_set(&sZoomIn, 0);
	atomic_set(&sZoomOut, 0);
	PressKey(window, key, modifiers);
	WaitUntil([&]() {
		return atomic_get(&sZoomIn) >= expectedIn
			&& atomic_get(&sZoomOut) >= expectedOut
			&& expectedIn + expectedOut > 0;
	}, 2000000);
	// Let any extra messages arrive.
	snooze(300000);
	int32 zoomIn = atomic_get(&sZoomIn);
	int32 zoomOut = atomic_get(&sZoomOut);
	CHECK(zoomIn == expectedIn && zoomOut == expectedOut,
		"%s (key 0x%02" B_PRIx32 ", \"%s\"): %" B_PRId32 " zoom in, %"
		B_PRId32 " zoom out (expected %" B_PRId32 ", %" B_PRId32 ")", name,
		key, Chars(key, modifiers).String(), zoomIn, zoomOut, expectedIn,
		expectedOut);
}


static void
Test()
{
	BrowserWindow* window = OpenBrowserWindow("about:blank");
	if (window == NULL)
		return;
	{
		BAutolock _(window);
		window->AddCommonFilter(new BMessageFilter(B_ANY_DELIVERY,
			B_ANY_SOURCE, &CountZoomMessages));
		// Keys go to the focus view: the page, as after clicking it.
		window->CurrentWebView()->MakeFocus(true);
	}

	sKeymap.SetToCurrent();

	const uint32 command = B_COMMAND_KEY | B_LEFT_COMMAND_KEY;
	const uint32 shift = B_SHIFT_KEY | B_LEFT_SHIFT_KEY;

	int32 plusKey = KeyFor("+", 0);
	int32 shiftedPlusKey = KeyFor("+", B_SHIFT_KEY);
	int32 minusKey = KeyFor("-", 0);

	CheckKey(window, "Command-Shift with the key that gives '+' with Shift",
		shiftedPlusKey, command | shift, 1, 0);
	CheckKey(window, "Command with that key unshifted", shiftedPlusKey,
		command, 1, 0);
	CheckKey(window, "Command-'+' (unshifted '+')", plusKey, command, 1, 0);
	CheckKey(window, "Command-keypad '+'", 0x3a, command, 1, 0);
	CheckKey(window, "Command-'-'", minusKey, command, 0, 1);
	CheckKey(window, "Command-keypad '-'", 0x25, command, 0, 1);
	CheckKey(window, "Shift-'+' without Command", shiftedPlusKey, shift, 0,
		0);
}


int
main()
{
	return RunInProcessBrowserTest(&Test);
}

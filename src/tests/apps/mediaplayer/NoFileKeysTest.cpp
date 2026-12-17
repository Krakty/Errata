/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #14483: MediaPlayer crashed when a
	playback key (V = stop, and its neighbours) was pressed before any file
	was opened. The PlaybackManager had no playing state yet.

	Starts MediaPlayer without a file, sends every playback key to its window
	as B_KEY_DOWN, and checks after each key that MediaPlayer still runs and
	answers a scripting request.
*/


#include <Application.h>
#include <InterfaceDefs.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>

#include <MessengerPrivate.h>
#include <TokenSpace.h>

#include <stdio.h>
#include <string.h>


static const char* kSignature = "application/x-vnd.Haiku-MediaPlayer";


struct Key {
	const char*	name;
	int32		key;
	int32		rawChar;
	int32		modifiers;
};


static const Key kKeys[] = {
	{ "V (stop)", 0x4f, 'v', 0 },
	{ "Alt+V", 0x4f, 'v', B_COMMAND_KEY },
	{ "C (pause)", 0x4e, 'c', 0 },
	{ "X (play/pause)", 0x4d, 'x', 0 },
	{ "Z (previous)", 0x4c, 'z', 0 },
	{ "B (next)", 0x50, 'b', 0 },
	{ "space", 0x5e, B_SPACE, 0 },
	{ "left", 0x61, B_LEFT_ARROW, 0 },
	{ "right", 0x63, B_RIGHT_ARROW, 0 },
	{ "up", 0x57, B_UP_ARROW, 0 },
	{ "down", 0x62, B_DOWN_ARROW, 0 },
	{ "home", 0x20, B_HOME, 0 },
	{ "end", 0x35, B_END, 0 },
	{ "page up", 0x21, B_PAGE_UP, 0 },
	{ "page down", 0x36, B_PAGE_DOWN, 0 },
	{ "m (mute)", 0x52, 'm', 0 },
};


static bool
alive(team_id team)
{
	team_info info;
	return get_team_info(team, &info) == B_OK;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-mediaplayer-nofile-test");

	team_id team;
	if (be_roster->Launch(kSignature, (BMessage*)NULL, &team) != B_OK) {
		printf("SKIP: can't launch MediaPlayer\n");
		return 2;
	}

	BMessenger player(kSignature, team);
	BMessenger window;
	for (int i = 0; i < 50 && !window.IsValid(); i++) {
		snooze(100000);
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Window", (int32)0);
		BMessage reply;
		if (player.SendMessage(&request, &reply, 1000000, 1000000) == B_OK)
			reply.FindMessenger("result", &window);
	}
	if (!window.IsValid()) {
		printf("FAIL: no MediaPlayer window\n");
		kill_team(team);
		return 1;
	}

	// Address the window's preferred handler (its focus view), as the
	// app_server does for a real key press.
	BMessenger focus;
	BMessenger::Private(focus).SetTo(team, BMessenger::Private(window).Port(),
		B_PREFERRED_TOKEN);

	int failures = 0;
	for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); i++) {
		BMessage keyDown(B_KEY_DOWN);
		keyDown.AddInt64("when", system_time());
		keyDown.AddInt32("key", kKeys[i].key);
		keyDown.AddInt32("raw_char", kKeys[i].rawChar);
		keyDown.AddInt32("modifiers", kKeys[i].modifiers);
		char bytes[2] = { (char)kKeys[i].rawChar, '\0' };
		keyDown.AddString("bytes", bytes);
		keyDown.AddData("byte", B_INT8_TYPE, bytes, 1);
		focus.SendMessage(&keyDown);
		snooze(500000);

		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Name");
		BMessage reply;
		bool answered = player.SendMessage(&request, &reply, 2000000, 2000000)
			== B_OK;
		if (!alive(team) || !answered) {
			printf("FAIL: MediaPlayer %s after %s\n",
				alive(team) ? "hangs" : "crashed", kKeys[i].name);
			failures++;
			break;
		}
		printf("ok: %s\n", kKeys[i].name);
	}

	if (alive(team))
		kill_team(team);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

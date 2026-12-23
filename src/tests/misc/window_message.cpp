/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Sends a message straight to a window of a running application, as a
	button of that window would. Unlike "hey", the message carries no
	specifiers, so it reaches the window's own MessageReceived() rather than
	its focus view. GUI tests use it to press buttons and pick menu items.

	Usage: window_message <app signature or name> <window title> <what>
		[<name>=<int32> | <name>=string:<text> ...]

	<what> is a four character code ('bapl') or a number. The window is
	found by its title; "*" takes the first window. Prints the reply.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>


static uint32
parse_what(const char* text)
{
	if (strlen(text) == 4 && strtoul(text, NULL, 0) == 0
		&& !(text[0] >= '0' && text[0] <= '9')) {
		return ((uint32)text[0] << 24) | ((uint32)text[1] << 16)
			| ((uint32)text[2] << 8) | (uint32)text[3];
	}
	return strtoul(text, NULL, 0);
}


static team_id
find_team(const char* app)
{
	team_id team = be_roster->TeamFor(app);
	if (team >= 0)
		return team;

	BList teams;
	be_roster->GetAppList(&teams);
	for (int32 i = 0; i < teams.CountItems(); i++) {
		team_id candidate = (team_id)(addr_t)teams.ItemAt(i);
		app_info info;
		if (be_roster->GetRunningAppInfo(candidate, &info) == B_OK
			&& strcmp(info.ref.name, app) == 0) {
			return candidate;
		}
	}
	return -1;
}


int
main(int argc, char** argv)
{
	if (argc < 4) {
		fprintf(stderr, "Usage: %s <app> <window title> <what> "
			"[<name>=<int32> | <name>=string:<text> ...]\n", argv[0]);
		return 2;
	}

	BApplication application("application/x-vnd.RenkuOS-window_message");

	team_id team = find_team(argv[1]);
	if (team < 0) {
		fprintf(stderr, "%s is not running\n", argv[1]);
		return 1;
	}
	BMessenger app(NULL, team);

	for (int32 index = 0; index < 256; index++) {
		// Ask the application for window <index>'s title and messenger. A
		// window that is busy (one that waits for an alert of its own, for
		// example) does not answer: skip it.
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Title");
		request.AddSpecifier("Window", index);
		BMessage reply;
		if (app.SendMessage(&request, &reply, 1000000, 1000000) != B_OK)
			continue;
		const char* title;
		if (reply.FindString("result", &title) != B_OK) {
			int32 error;
			if (reply.FindInt32("error", &error) == B_OK
				&& error == B_BAD_INDEX) {
				break;
			}
			continue;
		}
		if (strcmp(argv[2], "*") != 0 && strcmp(argv[2], title) != 0)
			continue;

		request.MakeEmpty();
		request.what = B_GET_PROPERTY;
		request.AddSpecifier("Messenger");
		request.AddSpecifier("Window", index);
		reply.MakeEmpty();
		BMessenger window;
		if (app.SendMessage(&request, &reply, 2000000, 2000000) != B_OK
			|| reply.FindMessenger("result", &window) != B_OK) {
			fprintf(stderr, "no messenger for window \"%s\"\n", title);
			return 1;
		}

		BMessage message(parse_what(argv[3]));
		for (int32 i = 4; i < argc; i++) {
			BString argument(argv[i]);
			int32 equals = argument.FindFirst('=');
			if (equals < 0)
				continue;
			BString name;
			argument.CopyInto(name, 0, equals);
			const char* value = argv[i] + equals + 1;
			if (strncmp(value, "string:", 7) == 0)
				message.AddString(name.String(), value + 7);
			else
				message.AddInt32(name.String(), atol(value));
		}
		status_t status = window.SendMessage(&message, (BHandler*)NULL,
			2000000);
		printf("sent to window \"%s\": %s\n", title, strerror(status));
		return status == B_OK ? 0 : 1;
	}

	fprintf(stderr, "no window \"%s\"\n", argv[2]);
	return 1;
}

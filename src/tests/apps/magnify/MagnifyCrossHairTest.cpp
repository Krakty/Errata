/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku ticket #14974: adding the second crosshair in Magnify hid the info
	bar and shrank the window to the pixel grid, while the "Info" setting
	still said the info was shown.

	The test launches Magnify (the given binary, or the installed one), makes
	sure the info is shown, adds two crosshairs through the window's own
	messages (as Alt-H does), and checks that the window did not shrink, that
	is, that the info bar is still there.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Entry.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>


static const char* kMagnifySignature = "application/x-vnd.Haiku-Magnify";
static const uint32 kMsgAddCrossHair = 'acrs';


static status_t
send_to_window(BMessenger& app, BMessage& message, BMessage* reply = NULL)
{
	message.AddSpecifier("Window", (int32)0);
	BMessage dummy;
	return app.SendMessage(&message, reply != NULL ? reply : &dummy, 2000000,
		2000000);
}


static bool
get_frame(BMessenger& app, BRect& frame)
{
	BMessage message(B_GET_PROPERTY);
	message.AddSpecifier("Frame");
	BMessage reply;
	return send_to_window(app, message, &reply) == B_OK
		&& reply.FindRect("result", &frame) == B_OK;
}


static bool
get_info(BMessenger& app, bool& info)
{
	BMessage message(B_GET_PROPERTY);
	message.AddSpecifier("Info");
	BMessage reply;
	return send_to_window(app, message, &reply) == B_OK
		&& reply.FindBool("result", &info) == B_OK;
}


static int sFailures = 0;
static int sChecks = 0;


static void
check(bool ok, const char* what)
{
	sChecks++;
	if (ok)
		printf("PASS: %s\n", what);
	else {
		printf("FAIL: %s\n", what);
		sFailures++;
	}
}


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "/boot/system/apps/Magnify";

	BApplication app("application/x-vnd.RenkuOS-MagnifyCrossHairTest");

	if (be_roster->IsRunning(kMagnifySignature)) {
		fprintf(stderr, "Magnify is already running, quit it first\n");
		return 2;
	}

	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK) {
		fprintf(stderr, "no Magnify binary at %s\n", path);
		return 2;
	}

	team_id team;
	status_t status = be_roster->Launch(&ref, (BMessage*)NULL, &team);
	if (status != B_OK) {
		fprintf(stderr, "could not launch %s: %s\n", path, strerror(status));
		return 2;
	}
	snooze(1500000);

	BMessenger magnify(NULL, team);

	BMessage showInfo(B_SET_PROPERTY);
	showInfo.AddSpecifier("Info");
	showInfo.AddBool("data", true);
	send_to_window(magnify, showInfo);
	snooze(500000);

	BRect before;
	bool ok = get_frame(magnify, before);
	check(ok, "the window frame can be read");
	if (ok) {
		printf("frame with the info bar: %g x %g\n", before.Width() + 1,
			before.Height() + 1);

		for (int i = 1; i <= 2; i++) {
			BMessage addCrossHair(kMsgAddCrossHair);
			send_to_window(magnify, addCrossHair);
			snooze(500000);

			BRect frame;
			get_frame(magnify, frame);
			printf("frame after crosshair %d: %g x %g\n", i,
				frame.Width() + 1, frame.Height() + 1);

			// the info bar grows for the crosshair coordinates; without it,
			// the window shrinks to the pixel grid
			char what[128];
			snprintf(what, sizeof(what),
				"the window does not shrink (info bar still shown) after "
				"adding crosshair %d", i);
			check(frame.Width() >= before.Width()
				&& frame.Height() >= before.Height(), what);
		}

		bool info = false;
		check(get_info(magnify, info) && info,
			"the \"Info\" property still reports the info as shown");
	}

	// kill it, so that it does not save its settings
	kill_team(team);

	if (sFailures > 0) {
		printf("%d of %d checks failed\n", sFailures, sChecks);
		return 1;
	}
	printf("all %d checks passed\n", sChecks);
	return 0;
}

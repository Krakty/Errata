/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #11485: DiskProbe's window for a string attribute, whose first tab
 * is the "String editor", could not be made wider: the text view of that
 * editor limited the width of the window to its initial width.
 *
 * The test opens the string attribute of a file it creates with the given
 * DiskProbe (as Tracker add-ons and DiskProbe's "Attributes" menu do, with
 * the attribute name in the B_REFS_RECEIVED message), asks the attribute
 * window for its frame, sets a frame 200 pixels wider and 50 higher by
 * scripting, which respects the size limits of the window, and checks that
 * the window took the new size.
 *
 *	DiskProbeStringEditorResizeTest [DiskProbe path]
 */


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Entry.h>
#include <File.h>
#include <Messenger.h>
#include <Rect.h>
#include <Roster.h>
#include <String.h>
#include <TypeConstants.h>


static const char* const kFile = "/tmp/DiskProbeStringEditorResizeTest.file";
static const char* const kAttribute = "test:comment";


static status_t
window_property(BMessenger& app, int32 window, const char* property,
	BMessage& reply)
{
	BMessage get(B_GET_PROPERTY);
	get.AddSpecifier(property);
	get.AddSpecifier("Window", window);
	status_t status = app.SendMessage(&get, &reply, 5000000LL, 5000000LL);
	if (status != B_OK)
		return status;

	int32 error;
	if (reply.FindInt32("error", &error) == B_OK && error != B_OK)
		return error;
	return B_OK;
}


static int32
find_attribute_window(BMessenger& app)
{
	// the title of the attribute window ends with the attribute name
	for (int32 tries = 0; tries < 40; tries++) {
		for (int32 i = 0; i < 8; i++) {
			BMessage reply;
			if (window_property(app, i, "Title", reply) != B_OK)
				break;

			BString title = reply.GetString("result", "");
			if (title.EndsWith(kAttribute))
				return i;
		}
		snooze(250000);
	}

	return -1;
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-DiskProbeResizeTest");

	const char* diskProbe = argc > 1 ? argv[1] : "/boot/system/apps/DiskProbe";

	BFile file(kFile, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	const char* value = "a string";
	if (file.InitCheck() != B_OK || file.WriteAttr(kAttribute, B_STRING_TYPE,
			0, value, strlen(value) + 1) < 0) {
		fprintf(stderr, "could not create %s\n", kFile);
		return 1;
	}
	file.Unset();

	entry_ref appRef;
	entry_ref fileRef;
	get_ref_for_path(diskProbe, &appRef);
	get_ref_for_path(kFile, &fileRef);

	BMessage refs(B_REFS_RECEIVED);
	refs.AddRef("refs", &fileRef);
	refs.AddString("attributes", kAttribute);

	team_id team;
	status_t status = be_roster->Launch(&appRef, &refs, &team);
	if (status != B_OK) {
		fprintf(stderr, "could not launch %s: %s\n", diskProbe,
			strerror(status));
		unlink(kFile);
		return 1;
	}

	BMessenger target(NULL, team);
	bool passed = false;

	int32 window = find_attribute_window(target);
	BMessage reply;
	if (window < 0) {
		fprintf(stderr, "no attribute window\n");
	} else if (window_property(target, window, "Frame", reply) != B_OK) {
		fprintf(stderr, "could not get the frame\n");
	} else {
		BRect frame = reply.GetRect("result", BRect());
		BRect wanted = frame;
		wanted.right += 200;
		wanted.bottom += 50;

		BMessage set(B_SET_PROPERTY);
		set.AddSpecifier("Frame");
		set.AddSpecifier("Window", window);
		set.AddRect("data", wanted);
		target.SendMessage(&set, &reply, 5000000LL, 5000000LL);
		snooze(500000);

		reply.MakeEmpty();
		window_property(target, window, "Frame", reply);
		BRect resized = reply.GetRect("result", BRect());

		printf("window was %g x %g, asked for %g x %g, is %g x %g\n",
			frame.Width(), frame.Height(), wanted.Width(), wanted.Height(),
			resized.Width(), resized.Height());
		passed = resized.Width() == wanted.Width()
			&& resized.Height() == wanted.Height();
	}

	kill_team(team);
	unlink(kFile);

	printf("%s\n", passed ? "PASS" : "FAIL");
	return passed ? 0 : 1;
}

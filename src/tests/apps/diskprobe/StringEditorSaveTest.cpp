/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #5074: a change made in the "String editor" of DiskProbe's
 * attribute window did not reach the editor until the tab or the window was
 * left, so "Save" stayed disabled and the change could not be saved from the
 * tab it was made in.
 *
 * The test opens the string attribute of a file it creates with the given
 * DiskProbe (with the attribute name in the B_REFS_RECEIVED message),
 * replaces the text of the string editor's text view by scripting, and
 * checks that the "Save" item of the window's menu gets enabled. It then
 * activates the window and waits ten seconds for Command+S, which the
 * caller sends (string_editor_save_test.sh does, through QEMU), and checks
 * that the attribute of the file has the new text.
 *
 * Then it sets a text that is longer than the attribute and saves through
 * the "Save" menu item. DiskProbe cannot change the size of an attribute:
 * the save used to write the first bytes of the text, as many as the
 * attribute had, without its terminating null and without saying anything.
 * Whatever the string editor shows when "Save" is chosen has to be what the
 * attribute holds afterwards, and it has to be a string that ends.
 *
 *	DiskProbeStringEditorSaveTest [DiskProbe path]
 */


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Entry.h>
#include <File.h>
#include <Messenger.h>
#include <Roster.h>
#include <String.h>
#include <TypeConstants.h>


static const char* const kFile = "/tmp/DiskProbeStringEditorSaveTest.file";
static const char* const kAttribute = "test:comment";
static const char* const kOldText = "old text";
static const char* const kNewText = "new";
static const char* const kLongText = "a text that is longer than the old one";

static const int32 kMaxDepth = 8;


static status_t
send(BMessenger& app, BMessage& message, BMessage& reply)
{
	status_t status = app.SendMessage(&message, &reply, 5000000LL,
		5000000LL);
	if (status != B_OK)
		return status;

	int32 error;
	if (reply.FindInt32("error", &error) == B_OK && error != B_OK)
		return error;
	return B_OK;
}


static void
add_view_path(BMessage& message, int32 window, const int32* path,
	int32 depth)
{
	// innermost first
	for (int32 i = depth - 1; i >= 0; i--)
		message.AddSpecifier("View", path[i]);
	message.AddSpecifier("Window", window);
}


/*!	Looks depth first for a view that has the text \a kOldText, which only
	the text view of the string editor has.
*/
static bool
find_text_view(BMessenger& app, int32 window, int32* path, int32& depth)
{
	if (depth > 0) {
		BMessage get(B_GET_PROPERTY);
		get.AddSpecifier("Text", (int32)0, (int32)strlen(kOldText));
		add_view_path(get, window, path, depth);
		BMessage reply;
		if (send(app, get, reply) == B_OK
			&& strcmp(reply.GetString("result", ""), kOldText) == 0) {
			return true;
		}
	}

	if (depth == kMaxDepth)
		return false;

	BMessage count(B_COUNT_PROPERTIES);
	count.AddSpecifier("View");
	add_view_path(count, window, path, depth);
	BMessage reply;
	if (send(app, count, reply) != B_OK)
		return false;

	int32 children = reply.GetInt32("result", 0);
	for (int32 i = 0; i < children; i++) {
		path[depth++] = i;
		if (find_text_view(app, window, path, depth))
			return true;
		depth--;
	}

	return false;
}


static int32
find_attribute_window(BMessenger& app)
{
	// the title of the attribute window ends with the attribute name
	for (int32 tries = 0; tries < 40; tries++) {
		for (int32 i = 0; i < 8; i++) {
			BMessage get(B_GET_PROPERTY);
			get.AddSpecifier("Title");
			get.AddSpecifier("Window", i);
			BMessage reply;
			if (send(app, get, reply) != B_OK)
				break;

			BString title = reply.GetString("result", "");
			if (title.EndsWith(kAttribute))
				return i;
		}
		snooze(250000);
	}

	return -1;
}


static bool
save_enabled(BMessenger& app, int32 window)
{
	BMessage get(B_GET_PROPERTY);
	get.AddSpecifier("Enabled");
	get.AddSpecifier("MenuItem", "Save");
	get.AddSpecifier("Menu", (int32)0);
	get.AddSpecifier("MenuBar");
	get.AddSpecifier("Window", window);
	BMessage reply;
	if (send(app, get, reply) != B_OK) {
		fprintf(stderr, "could not ask the \"Save\" item\n");
		return false;
	}
	return reply.GetBool("result", false);
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-DiskProbeSaveTest");

	const char* diskProbe = argc > 1 ? argv[1] : "/boot/system/apps/DiskProbe";

	BFile file(kFile, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK || file.WriteAttr(kAttribute, B_STRING_TYPE,
			0, kOldText, strlen(kOldText) + 1) < 0) {
		fprintf(stderr, "could not create %s\n", kFile);
		return 1;
	}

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
	bool enabled = false;
	bool saved = false;
	bool longSaved = false;

	int32 window = find_attribute_window(target);
	int32 path[kMaxDepth];
	int32 depth = 0;
	if (window < 0) {
		fprintf(stderr, "no attribute window\n");
	} else if (!find_text_view(target, window, path, depth)) {
		fprintf(stderr, "no text view with the attribute's text\n");
	} else {
		printf("\"Save\" enabled before the change: %d\n",
			save_enabled(target, window));

		BMessage set(B_SET_PROPERTY);
		set.AddSpecifier("Text", (int32)0, (int32)strlen(kOldText));
		add_view_path(set, window, path, depth);
		set.AddString("data", kNewText);
		BMessage reply;
		if (send(target, set, reply) != B_OK)
			fprintf(stderr, "could not set the text\n");
		snooze(1000000);

		enabled = save_enabled(target, window);
		printf("\"Save\" enabled after the change: %d\n", enabled);

		BMessage activate(B_SET_PROPERTY);
		activate.AddSpecifier("Active");
		activate.AddSpecifier("Window", window);
		activate.AddBool("data", true);
		send(target, activate, reply);

		printf("waiting for Command+S\n");
		fflush(stdout);
		snooze(10000000);

		char buffer[64] = "";
		file.ReadAttr(kAttribute, B_STRING_TYPE, 0, buffer,
			sizeof(buffer) - 1);
		printf("attribute in the file: \"%s\"\n", buffer);
		saved = strcmp(buffer, kNewText) == 0;

		// a text longer than the attribute
		BMessage setLong(B_SET_PROPERTY);
		setLong.AddSpecifier("Text", (int32)0, (int32)strlen(kOldText));
		add_view_path(setLong, window, path, depth);
		setLong.AddString("data", kLongText);
		if (send(target, setLong, reply) != B_OK)
			fprintf(stderr, "could not set the long text\n");
		snooze(1000000);

		BMessage getText(B_GET_PROPERTY);
		getText.AddSpecifier("Text", (int32)0, (int32)strlen(kLongText));
		add_view_path(getText, window, path, depth);
		BMessage textReply;
		send(target, getText, textReply);
		BString shown = textReply.GetString("result", "(none)");

		BMessage save(B_EXECUTE_PROPERTY);
		save.AddSpecifier("MenuItem", "Save");
		save.AddSpecifier("Menu", (int32)0);
		save.AddSpecifier("MenuBar");
		save.AddSpecifier("Window", window);
		if (send(target, save, reply) != B_OK)
			fprintf(stderr, "could not invoke \"Save\"\n");
		snooze(1000000);

		char raw[64];
		memset(raw, 'X', sizeof(raw));
		ssize_t size = file.ReadAttr(kAttribute, B_STRING_TYPE, 0, raw,
			sizeof(raw));
		bool terminated = size > 0 && memchr(raw, 0, size) != NULL;
		BString stored(raw, size > 0 ? size : 0);
		printf("after setting \"%s\": the editor shows \"%s\", the "
			"attribute (%d bytes, %s) holds \"%s\"\n", kLongText,
			shown.String(), (int)size,
			terminated ? "terminated" : "NOT terminated", stored.String());
		longSaved = terminated && shown == raw;
	}

	kill_team(team);
	unlink(kFile);

	bool passed = enabled && saved && longSaved;
	printf("%s\n", passed ? "PASS" : "FAIL");
	return passed ? 0 : 1;
}

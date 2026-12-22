/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #17183: when an application launched from the Deskbar failed to
 * start, the Deskbar showed the error alert synchronously on its application
 * thread, and launched nothing else until the alert was closed.
 *
 * The test asks the running Deskbar to open a program that can't be loaded
 * (as its menu items do, with B_REFS_RECEIVED), which brings up the alert,
 * then asks it to open DeskCalc and checks that DeskCalc starts while the
 * alert is still open. It finds the alert in the app_server window list (the
 * Deskbar itself may not answer while it is blocked), and closes it and
 * DeskCalc afterwards.
 */


#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <Application.h>
#include <Entry.h>
#include <File.h>
#include <Message.h>
#include <Messenger.h>
#include <NodeInfo.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>
#include <Window.h>

#include <MessengerPrivate.h>
#include <WindowInfo.h>


static const char* kDeskbarSignature = "application/x-vnd.Be-TSKB";
static const char* kDeskCalcSignature = "application/x-vnd.Haiku-DeskCalc";


// Returns a messenger to the Deskbar's alert window, if one is open.
static BMessenger
find_alert(team_id deskbarTeam)
{
	BMessenger alert;
	int32 count;
	int32* tokens = get_token_list(deskbarTeam, &count);
	if (tokens == NULL)
		return alert;
	for (int32 i = 0; i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		if (getenv("DLT_DEBUG") != NULL) {
			printf("window %" B_PRId32 ": \"%s\" feel %" B_PRIu32 " layer %"
				B_PRId32 " hidden %" B_PRId32 "\n", tokens[i], info->name, info->feel,
				info->layer, info->show_hide_level);
		}
		// A BAlert's window has no title; the Deskbar's own windows have
		// names. Check the feel to be sure.
		if (info->feel == B_MODAL_APP_WINDOW_FEEL && info->name[0] == '\0'
			&& info->team == deskbarTeam) {
			BMessenger::Private(alert).SetTo(info->team, info->client_port,
				info->client_token);
		}
		free(info);
	}
	free(tokens);
	return alert;
}


static void
open_with_deskbar(BMessenger& deskbar, const char* path)
{
	entry_ref ref;
	get_ref_for_path(path, &ref);
	BMessage refs(B_REFS_RECEIVED);
	refs.AddRef("refs", &ref);
	deskbar.SendMessage(&refs);
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-DeskbarLaunchWhileAlertTest");

	BMessenger deskbar(kDeskbarSignature);
	if (!deskbar.IsValid()) {
		printf("FAIL: the Deskbar is not running\n");
		return 2;
	}
	if (be_roster->IsRunning(kDeskCalcSignature)) {
		printf("FAIL: setup, DeskCalc is already running\n");
		return 2;
	}

	// An "application" that can't be loaded: not an ELF file.
	BString path;
	path.SetToFormat("/tmp/deskbar_broken_app_%" B_PRId32, find_thread(NULL));
	BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	file.Write("not a program\n", 14);
	BNodeInfo(&file).SetType("application/x-vnd.Be-elfexecutable");
	file.Unset();
	chmod(path.String(), 0755);

	team_id deskbarTeam = deskbar.Team();
	if (find_alert(deskbarTeam).IsValid()) {
		printf("FAIL: setup, a Deskbar alert is already open\n");
		return 2;
	}
	open_with_deskbar(deskbar, path.String());
	BMessenger alert;
	for (int i = 0; i < 50 && !alert.IsValid(); i++) {
		snooze(100000);
		alert = find_alert(deskbarTeam);
	}
	bool alertOpen = alert.IsValid();
	printf("the error alert is %s\n", alertOpen ? "open" : "missing");

	open_with_deskbar(deskbar, "/boot/system/apps/DeskCalc");
	bool started = false;
	for (int i = 0; i < 50 && !started; i++) {
		snooze(100000);
		started = be_roster->IsRunning(kDeskCalcSignature);
	}
	printf("DeskCalc %s while the alert is open\n",
		started ? "started" : "did not start");

	// close the alert, then DeskCalc (which starts once the alert is gone
	// when the bug is present)
	if (alertOpen)
		alert.SendMessage(B_QUIT_REQUESTED);
	for (int i = 0; i < 50 && !be_roster->IsRunning(kDeskCalcSignature);
			i++) {
		snooze(100000);
	}
	BMessenger(kDeskCalcSignature).SendMessage(B_QUIT_REQUESTED);
	unlink(path.String());

	if (!alertOpen) {
		printf("FAIL: setup, no alert came up\n");
		return 2;
	}
	if (!started) {
		printf("FAIL: the alert blocked the launch\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}

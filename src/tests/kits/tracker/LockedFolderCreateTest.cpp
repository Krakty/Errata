/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #18824: files created in a folder while a program held a
	BNode lock on it did not show up in the folder's Tracker window, also
	after the lock was released.

	Runs on Haiku, against the running Tracker: opens a new folder in
	Tracker, locks the folder, creates five files in it, unlocks it, and
	asks the window through scripting which entries it shows.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <AppDefs.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Messenger.h>
#include <Path.h>
#include <PropertyInfo.h>


static const char* kTrackerSignature = "application/x-vnd.Be-TRAK";
static const int32 kFileCount = 5;


static status_t
get_entries(const char* windowName, BMessage& reply)
{
	BMessenger tracker(kTrackerSignature);
	BMessage request(B_GET_PROPERTY);
	request.AddSpecifier("Entry");
	request.AddSpecifier("Poses");
	request.AddSpecifier("Window", windowName);
	reply.MakeEmpty();
	status_t status = tracker.SendMessage(&request, &reply, 2000000,
		2000000);
	if (status != B_OK)
		return status;
	int32 error;
	if (reply.FindInt32("error", &error) == B_OK && error != B_OK)
		return error;
	return B_OK;
}


static int32
count_entries(BMessage& reply)
{
	type_code type;
	int32 count = 0;
	if (reply.GetInfo("result", &type, &count) != B_OK)
		return 0;
	return count;
}


int
main()
{
	BPath path;
	if (find_directory(B_USER_DIRECTORY, &path) != B_OK)
		return 2;
	char name[64];
	snprintf(name, sizeof(name), "locked_folder_test_%d", (int)getpid());
	path.Append(name);

	BDirectory home;
	BDirectory folder;
	BPath parent;
	path.GetParent(&parent);
	if (home.SetTo(parent.Path()) != B_OK
		|| home.CreateDirectory(name, &folder) != B_OK) {
		printf("could not create %s\n", path.Path());
		return 2;
	}

	// open the folder in Tracker
	entry_ref ref;
	get_ref_for_path(path.Path(), &ref);
	BMessage open(B_REFS_RECEIVED);
	open.AddRef("refs", &ref);
	BMessenger(kTrackerSignature).SendMessage(&open);

	BMessage reply;
	bool windowOpen = false;
	for (int i = 0; i < 20 && !windowOpen; i++) {
		usleep(250000);
		windowOpen = get_entries(name, reply) == B_OK;
	}
	if (!windowOpen) {
		printf("Tracker did not open %s\n", path.Path());
		return 2;
	}

	status_t status = folder.Lock();
	if (status != B_OK) {
		printf("could not lock the folder: %s\n", strerror(status));
		return 2;
	}
	for (int32 i = 0; i < kFileCount; i++) {
		char fileName[32];
		snprintf(fileName, sizeof(fileName), "file%" B_PRId32, i);
		BFile file;
		folder.CreateFile(fileName, &file);
		usleep(100000);
	}
	usleep(500000);
	folder.Unlock();

	int32 count = 0;
	for (int i = 0; i < 20; i++) {
		usleep(250000);
		if (get_entries(name, reply) == B_OK)
			count = count_entries(reply);
		if (count == kFileCount)
			break;
	}

	// close the window and clean up
	BMessage quit(B_QUIT_REQUESTED);
	quit.AddSpecifier("Window", name);
	BMessenger(kTrackerSignature).SendMessage(&quit);
	for (int32 i = 0; i < kFileCount; i++) {
		char fileName[32];
		snprintf(fileName, sizeof(fileName), "file%" B_PRId32, i);
		BEntry(&folder, fileName).Remove();
	}
	BEntry(path.Path()).Remove();

	printf("the window shows %" B_PRId32 " of the %" B_PRId32 " files\n",
		count, kFileCount);
	if (count != kFileCount) {
		printf("FAIL: files created in the locked folder are missing\n");
		return 1;
	}
	printf("PASS: all files show up once the folder is unlocked\n");
	return 0;
}

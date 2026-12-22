/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A media add-on that has no flavor when media_addon_server loads it, as
 * usb_webcam without a camera, must stay loaded: it can only announce a
 * device that appears later while it runs.
 *
 * The test copies hotplug_test_addon, from the directory of this program,
 * to the user's non-packaged media add-ons, waits until media_addon_server
 * has loaded it and had time to unload it again, then makes its device
 * appear. The flavor must then be listed as a dormant node, and go away
 * with the device. Removing the file of an add-on without flavors must still
 * unload it. Needs a running media_addon_server.
 */


#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <MediaAddOn.h>
#include <MediaRoster.h>
#include <Path.h>

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hotplug_test.h"


static bool
exists(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0;
}


/*!	Returns the highest add-on id among the listed flavors of the test
	add-on, or 0 if there is none; with \a onlyID, whether that add-on has
	one listed (its id or 0).
*/
static media_addon_id
listed_add_on(media_addon_id onlyID = -1)
{
	dormant_node_info infos[16];
	int32 count = 16;
	if (BMediaRoster::Roster()->GetDormantNodes(infos, &count, NULL, NULL,
			kFlavorName, B_PHYSICAL_INPUT, 0) != B_OK) {
		return 0;
	}
	media_addon_id highest = 0;
	for (int32 i = 0; i < count; i++) {
		if (onlyID >= 0 && infos[i].addon != onlyID)
			continue;
		if (infos[i].addon > highest)
			highest = infos[i].addon;
	}
	return highest;
}


static bool
wait_for_file(const char* path, bool present, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	while (exists(path) != present && system_time() < end)
		snooze(100000);
	return exists(path) == present;
}


static status_t
copy_file(const char* from, const char* to)
{
	BFile source(from, B_READ_ONLY);
	BFile target(to, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (source.InitCheck() != B_OK || target.InitCheck() != B_OK)
		return B_ERROR;
	char buffer[65536];
	ssize_t bytes;
	while ((bytes = source.Read(buffer, sizeof(buffer))) > 0) {
		if (target.Write(buffer, bytes) != bytes)
			return B_ERROR;
	}
	return bytes < 0 ? (status_t)bytes : B_OK;
}


int
main(int argc, char** argv)
{
	status_t status;
	BMediaRoster* roster = BMediaRoster::Roster(&status);
	if (roster == NULL) {
		printf("SKIP: no media roster: %s\n", strerror(status));
		return 0;
	}

	BPath source(argv[0]);
	source.GetParent(&source);
	source.Append("hotplug_test_addon");
	if (!exists(source.Path())) {
		printf("FAIL: %s is missing\n", source.Path());
		return 1;
	}

	BPath target;
	find_directory(B_USER_NONPACKAGED_ADDONS_DIRECTORY, &target, true);
	target.Append("media");
	create_directory(target.Path(), 0755);
	target.Append("media_addon_hotplug_test_addon");

	int failures = 0;
	unlink(kPresentFile);

	// Without a device, the add-on stays loaded, and still goes when its
	// file is removed.
	unlink(kLoadedFile);
	if (copy_file(source.Path(), target.Path()) != B_OK) {
		printf("FAIL: cannot install %s\n", target.Path());
		return 1;
	}
	if (!wait_for_file(kLoadedFile, true, 10000000)) {
		printf("FAIL: media_addon_server did not load the add-on\n");
		unlink(target.Path());
		return 1;
	}
	// Give media_addon_server the time to unload an add-on without flavors,
	// as it would at startup. The add-on removes kLoadedFile when unloaded.
	snooze(2000000);
	bool stayed = exists(kLoadedFile);
	printf("%s: the add-on without flavors %s loaded\n",
		stayed ? "PASS" : "FAIL", stayed ? "stays" : "did not stay");
	if (!stayed)
		failures++;

	unlink(target.Path());
	bool unloaded = wait_for_file(kLoadedFile, false, 5000000);
	printf("%s: it is unloaded once its file is removed\n",
		unloaded ? "PASS" : "FAIL");
	if (!unloaded)
		failures++;

	// A device that appears later is listed, and withdrawn when it goes.
	// Flavors are told apart by the id of this installation of the add-on.
	media_addon_id before = listed_add_on();
	unlink(kLoadedFile);
	if (copy_file(source.Path(), target.Path()) != B_OK
		|| !wait_for_file(kLoadedFile, true, 10000000)) {
		printf("FAIL: the add-on was not installed and loaded again\n");
		unlink(target.Path());
		return 1;
	}
	snooze(2000000);

	FILE* present = fopen(kPresentFile, "w");
	if (present != NULL)
		fclose(present);
	media_addon_id id = 0;
	bigtime_t end = system_time() + 5000000;
	while (system_time() < end) {
		id = listed_add_on();
		if (id > before)
			break;
		snooze(100000);
	}
	bool appeared = id > before;
	printf("%s: a device that appears later is listed\n",
		appeared ? "PASS" : "FAIL");
	if (!appeared)
		failures++;

	unlink(kPresentFile);
	if (appeared) {
		end = system_time() + 5000000;
		while (listed_add_on(id) != 0 && system_time() < end)
			snooze(100000);
		bool gone = listed_add_on(id) == 0;
		printf("%s: and is withdrawn when it goes\n",
			gone ? "PASS" : "FAIL");
		if (!gone)
			failures++;
	}

	// The node of the device holds a reference to the add-on, which it
	// returns through DormantNodeManager::PutAddOnDelayed() when it is
	// deleted: once the file is removed, the add-on is unloaded after that
	// delay. It used to stay loaded for good, its watcher thread still
	// asking for rescans of an add-on the server had forgotten.
	unlink(target.Path());
	bigtime_t removed = system_time();
	unloaded = wait_for_file(kLoadedFile, false, 10000000);
	printf("%s: the add-on whose node was instantiated is unloaded once its "
		"file is removed (after %" B_PRIdBIGTIME " ms)\n",
		unloaded ? "PASS" : "FAIL", (system_time() - removed) / 1000);
	if (!unloaded)
		failures++;

	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

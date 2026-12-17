/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #17498: moving a folder to the Trash when the Trash already
	held a folder of the same name took long, because Tracker merged the two
	folders file by file, replacing the files of the first folder that had
	the same names, instead of moving the second one in under a new name.

	Runs on Haiku, against the running Tracker: makes two folders named
	"work" with different files, has Tracker move both to the Trash, and
	checks that the Trash holds both, each with its own files and original
	path.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Messenger.h>
#include <Node.h>
#include <Path.h>
#include <String.h>


static const char* kTrackerSignature = "application/x-vnd.Be-TRAK";
static const uint32 kMoveToTrash = 'Ttrs';
static const char* kAttrOriginalPath = "_trk/original_path";


static bool
make_folder(const char* path, const char* content)
{
	if (create_directory(path, 0755) != B_OK)
		return false;
	for (int i = 0; i < 3; i++) {
		BString name;
		name.SetToFormat("%s/sub%d", path, i);
		if (create_directory(name.String(), 0755) != B_OK)
			return false;
		for (int j = 0; j < 20; j++) {
			BString file;
			file.SetToFormat("%s/file%d", name.String(), j);
			BFile out(file.String(), B_WRITE_ONLY | B_CREATE_FILE);
			if (out.Write(content, strlen(content)) < 0)
				return false;
		}
	}
	BString own;
	own.SetToFormat("%s/only_%s", path, content);
	return BFile(own.String(), B_WRITE_ONLY | B_CREATE_FILE).InitCheck()
		== B_OK;
}


static bool
trash(const char* path)
{
	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK)
		return false;
	BMessage message(kMoveToTrash);
	message.AddRef("refs", &ref);
	if (BMessenger(kTrackerSignature).SendMessage(&message) != B_OK)
		return false;
	for (int i = 0; i < 100; i++) {
		if (!BEntry(path).Exists())
			return true;
		usleep(100000);
	}
	return false;
}


// Returns the name of the folder in the Trash whose original path is
// originalPath, and checks that it holds only its own files.
static BString
check_trashed(BDirectory& trashDir, const char* originalPath,
	const char* content, bool& intact)
{
	intact = false;
	trashDir.Rewind();
	BEntry entry;
	while (trashDir.GetNextEntry(&entry) == B_OK) {
		BNode node(&entry);
		BString original;
		if (node.ReadAttrString(kAttrOriginalPath, &original) != B_OK
			|| original != originalPath) {
			continue;
		}
		BPath path(&entry);
		BString other(content[0] == 'a' ? "b" : "a");
		BString own;
		own.SetToFormat("%s/only_%s", path.Path(), content);
		BString foreign;
		foreign.SetToFormat("%s/only_%s", path.Path(), other.String());
		BString sample;
		sample.SetToFormat("%s/sub1/file7", path.Path());
		char buffer[16] = {};
		BFile(sample.String(), B_READ_ONLY).Read(buffer, sizeof(buffer) - 1);
		intact = BEntry(own.String()).Exists()
			&& !BEntry(foreign.String()).Exists()
			&& strcmp(buffer, content) == 0;
		return entry.Name();
	}
	return "";
}


static void
remove_tree(const char* path)
{
	BString command;
	command.SetToFormat("rm -rf '%s'", path);
	system(command.String());
}


int
main()
{
	BPath home;
	find_directory(B_USER_DIRECTORY, &home);
	BString base;
	base.SetToFormat("%s/trash_same_name_test_%d", home.Path(),
		(int)getpid());
	BString first(base);
	first << "/a/work";
	BString second(base);
	second << "/b/work";
	if (create_directory(first.String(), 0755) != B_OK
		|| create_directory(second.String(), 0755) != B_OK) {
		printf("could not set up %s\n", base.String());
		return 2;
	}
	remove_tree(first.String());
	remove_tree(second.String());
	if (!make_folder(first.String(), "a") || !make_folder(second.String(), "b")) {
		printf("could not set up %s\n", base.String());
		return 2;
	}

	BPath trashPath;
	find_directory(B_TRASH_DIRECTORY, &trashPath);
	BDirectory trashDir(trashPath.Path());

	bool trashed = trash(first.String());
	trashed = trash(second.String()) && trashed;
	sleep(2);
		// let Tracker finish

	bool firstIntact;
	bool secondIntact;
	BString firstName = check_trashed(trashDir, first.String(), "a",
		firstIntact);
	BString secondName = check_trashed(trashDir, second.String(), "b",
		secondIntact);

	printf("first folder: \"%s\" in the Trash, %s\n", firstName.String(),
		firstIntact ? "intact" : "changed");
	printf("second folder: \"%s\" in the Trash, %s\n", secondName.String(),
		secondIntact ? "intact" : "changed or missing");

	// clean up
	if (firstName.Length() > 0) {
		BPath path(trashPath.Path(), firstName.String());
		remove_tree(path.Path());
	}
	if (secondName.Length() > 0 && secondName != firstName) {
		BPath path(trashPath.Path(), secondName.String());
		remove_tree(path.Path());
	}
	remove_tree(base.String());

	if (!trashed) {
		printf("FAIL: Tracker did not move both folders\n");
		return 1;
	}
	if (!firstIntact || !secondIntact || firstName == secondName) {
		printf("FAIL: the folders were merged in the Trash\n");
		return 1;
	}
	printf("PASS: both folders are in the Trash, each with its own files\n");
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #8321 as far as Tracker is concerned:
	when a copy or move replaces an entry that is a symbolic link, Tracker
	must replace the link itself and leave the file the link points to alone.

	The test copies and moves files and a folder with Tracker's own
	FSMoveToFolder() onto entries of the same name that are symbolic links to
	"master" files, and answers every alert with "Replace".

	Usage: ReplaceSymlinkTest <empty scratch dir>
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <OS.h>
#include <Path.h>
#include <String.h>
#include <TextView.h>

#include "Commands.h"
#include "FSUtils.h"


using namespace BPrivate;


static BString sBase;
static int sFailures = 0;
static int32 sAlerts = 0;
static volatile bool sStopClicker = false;


static BString
cat(const BString& base, const char* path)
{
	BString result(base);
	result << path;
	return result;
}


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", condition ? "ok  " : "FAIL", what);
	if (!condition)
		sFailures++;
}


static bool
is_link(const BString& path)
{
	struct stat st;
	return lstat(path.String(), &st) == 0 && S_ISLNK(st.st_mode);
}


static bool
is_file_with(const BString& path, const char* content)
{
	struct stat st;
	if (lstat(path.String(), &st) != 0 || !S_ISREG(st.st_mode))
		return false;
	BFile file(path.String(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return false;
	char buffer[256];
	ssize_t bytes = file.Read(buffer, sizeof(buffer) - 1);
	if (bytes < 0)
		return false;
	buffer[bytes] = '\0';
	return strcmp(buffer, content) == 0;
}


static void
make_file(const BString& path, const char* content)
{
	BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	if (file.InitCheck() != B_OK
		|| file.Write(content, strlen(content)) != (ssize_t)strlen(content)) {
		fprintf(stderr, "cannot create %s\n", path.String());
		exit(2);
	}
}


static void
make_dir(const BString& path)
{
	if (mkdir(path.String(), 0755) != 0) {
		fprintf(stderr, "cannot create %s\n", path.String());
		exit(2);
	}
}


static void
make_link(const BString& path, const BString& target)
{
	if (symlink(target.String(), path.String()) != 0) {
		fprintf(stderr, "cannot create %s\n", path.String());
		exit(2);
	}
}


//! Answers every alert with "Replace".
static status_t
alert_clicker(void*)
{
	while (!sStopClicker) {
		for (int32 i = 0; be_app->Lock(); i++) {
			BWindow* window = be_app->WindowAt(i);
			be_app->Unlock();
			if (window == NULL)
				break;

			BAlert* alert = dynamic_cast<BAlert*>(window);
			if (alert == NULL || !alert->Lock())
				continue;

			BButton* replace = NULL;
			for (int32 b = 0; alert->ButtonAt(b) != NULL; b++) {
				if (strcmp(alert->ButtonAt(b)->Label(), "Replace") == 0)
					replace = alert->ButtonAt(b);
			}
			if (!alert->IsHidden()) {
				printf("  alert: \"%s\" -> %s\n", alert->TextView()->Text(),
					replace != NULL ? "Replace" : "(no Replace button)");
				if (replace != NULL) {
					atomic_add(&sAlerts, 1);
					replace->Invoke();
					alert->Hide();
				}
			}
			alert->Unlock();
		}
		snooze(20000);
	}
	return B_OK;
}


//! Copies or moves \a names (inside \a from) to \a to with Tracker's task.
static void
tracker_transfer(const BString& from, const char* const* names,
	const BString& to, uint32 mode)
{
	BObjectList<entry_ref, true>* list = new BObjectList<entry_ref, true>;
	for (int32 i = 0; names[i] != NULL; i++) {
		BString path(from);
		path << "/" << names[i];
		entry_ref* ref = new entry_ref;
		if (get_ref_for_path(path.String(), ref) != B_OK) {
			fprintf(stderr, "no ref for %s\n", path.String());
			exit(2);
		}
		list->AddItem(ref);
	}

	// FSMoveToFolder() starts a thread, which owns the list and the entry.
	FSMoveToFolder(list, new BEntry(to.String()), mode);
	thread_id task = -1;
	for (int i = 0; i < 50 && task < 0; i++) {
		task = find_thread("MoveTask");
		if (task < 0)
			snooze(10000);
	}
	if (task >= 0) {
		status_t result;
		wait_for_thread(task, &result);
	} else
		snooze(2000000);
}


static void
run_tests()
{
	BString b(sBase);
	make_dir(cat(b, "/src"));
	make_dir(cat(b, "/dest"));
	make_dir(cat(b, "/masters"));

	printf("case copy: a file copied onto a symlink\n");
	make_file(cat(b, "/masters/m1"), "master 1");
	make_link(cat(b, "/dest/doc1.txt"), cat(b, "/masters/m1"));
	make_file(cat(b, "/src/doc1.txt"), "new 1");
	const char* copyCase[] = { "doc1.txt", NULL };
	int32 alerts = sAlerts;
	tracker_transfer(cat(b, "/src"), copyCase, cat(b, "/dest"),
		kCopySelectionTo);
	check(sAlerts > alerts, "Tracker asked to replace");
	check(is_file_with(cat(b, "/masters/m1"), "master 1"),
		"the link target is unchanged");
	check(is_file_with(cat(b, "/dest/doc1.txt"), "new 1"),
		"the link was replaced by the copied file");

	printf("case move: a file moved onto a symlink (same volume)\n");
	make_file(cat(b, "/masters/m2"), "master 2");
	make_link(cat(b, "/dest/doc2.txt"), "../masters/m2");
	make_file(cat(b, "/src/doc2.txt"), "new 2");
	const char* moveCase[] = { "doc2.txt", NULL };
	alerts = sAlerts;
	tracker_transfer(cat(b, "/src"), moveCase, cat(b, "/dest"),
		kMoveSelectionTo);
	check(sAlerts > alerts, "Tracker asked to replace");
	check(is_file_with(cat(b, "/masters/m2"), "master 2"),
		"the link target is unchanged");
	check(is_file_with(cat(b, "/dest/doc2.txt"), "new 2"),
		"the link was replaced by the moved file");

	printf("case folder: a folder copied into a folder holding a symlink\n");
	make_file(cat(b, "/masters/m3"), "master 3");
	make_dir(cat(b, "/dest/folder"));
	make_link(cat(b, "/dest/folder/f.txt"), cat(b, "/masters/m3"));
	make_dir(cat(b, "/src/folder"));
	make_file(cat(b, "/src/folder/f.txt"), "new 3");
	const char* folderCase[] = { "folder", NULL };
	alerts = sAlerts;
	tracker_transfer(cat(b, "/src"), folderCase, cat(b, "/dest"),
		kCopySelectionTo);
	check(sAlerts > alerts, "Tracker asked to replace");
	check(is_file_with(cat(b, "/masters/m3"), "master 3"),
		"the link target is unchanged");
	check(is_file_with(cat(b, "/dest/folder/f.txt"), "new 3"),
		"the link in the folder was replaced by the copied file");
	check(!is_link(cat(b, "/dest/folder/f.txt")), "no link left behind");
}


static status_t
test_thread(void*)
{
	thread_id clicker = spawn_thread(alert_clicker, "alert clicker",
		B_NORMAL_PRIORITY, NULL);
	resume_thread(clicker);

	run_tests();

	sStopClicker = true;
	status_t result;
	wait_for_thread(clicker, &result);

	printf("%d failure(s)\n", sFailures);
	be_app->PostMessage(B_QUIT_REQUESTED);
	return B_OK;
}


class TestApp : public BApplication {
public:
	TestApp()
		:
		BApplication("application/x-vnd.RenkuOS-ReplaceSymlinkTest")
	{
	}

	virtual void ReadyToRun()
	{
		resume_thread(spawn_thread(test_thread, "tests", B_NORMAL_PRIORITY,
			NULL));
	}
};


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "Usage: %s <empty scratch dir>\n", argv[0]);
		return 2;
	}
	sBase = argv[1];

	TestApp app;
	app.Run();
	return sFailures == 0 ? 0 : 1;
}

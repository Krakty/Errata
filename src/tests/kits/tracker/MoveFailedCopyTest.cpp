/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #4860: a Tracker move to another volume
	removed the source of every file whose copy had failed once the user
	acknowledged the error, so the file was lost.

	The test moves files and folders with Tracker's own FSMoveToFolder() from
	the source directory to a destination directory on another volume, whose
	file system refuses some of the names (a FAT volume: ':' and '?' are not
	allowed). Every alert Tracker shows is answered with "OK", which is what
	a user does to let the rest of the move go on.

	Usage: MoveFailedCopyTest <source dir> <destination dir on FAT>
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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


static BString sSource;
static BString sDestination;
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
exists(const BString& path)
{
	struct stat st;
	return lstat(path.String(), &st) == 0;
}


static bool
has_content(const BString& path, const char* content)
{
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


//! Answers every alert with "OK" (that is "continue" for file errors).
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

			BButton* ok = NULL;
			for (int32 b = 0; alert->ButtonAt(b) != NULL; b++) {
				if (strcmp(alert->ButtonAt(b)->Label(), "OK") == 0)
					ok = alert->ButtonAt(b);
			}
			if (ok != NULL && !alert->IsHidden()) {
				printf("  alert: \"%s\" -> OK\n", alert->TextView()->Text());
				atomic_add(&sAlerts, 1);
				ok->Invoke();
				// The alert quits after this; don't answer it twice.
				alert->Hide();
			}
			alert->Unlock();
		}
		snooze(20000);
	}
	return B_OK;
}


//! Moves \a names (inside the source directory) with Tracker's move task.
static void
tracker_move(const char* const* names)
{
	BObjectList<entry_ref, true>* list = new BObjectList<entry_ref, true>;
	for (int32 i = 0; names[i] != NULL; i++) {
		BString path(sSource);
		path << "/" << names[i];
		entry_ref* ref = new entry_ref;
		if (get_ref_for_path(path.String(), ref) != B_OK) {
			fprintf(stderr, "no ref for %s\n", path.String());
			exit(2);
		}
		list->AddItem(ref);
	}

	// FSMoveToFolder() starts a "MoveTask" thread, which owns the list and
	// the entry.
	FSMoveToFolder(list, new BEntry(sDestination.String()), kMoveSelectionTo);
	thread_id task = find_thread("MoveTask");
	if (task >= 0) {
		status_t result;
		wait_for_thread(task, &result);
	}
}


static void
run_tests()
{
	BString s(sSource), d(sDestination);

	// 1. A single file that the destination can't take (the ticket).
	printf("case file: a file whose copy fails\n");
	make_file(cat(s, "/bad:name.txt"), "precious 1");
	const char* fileCase[] = { "bad:name.txt", NULL };
	int32 alerts = sAlerts;
	tracker_move(fileCase);
	check(sAlerts > alerts, "Tracker reported the failed copy");
	check(has_content(cat(s, "/bad:name.txt"), "precious 1"),
		"the source file is still there");

	// 2. A folder with good and bad entries, and a subfolder with both.
	printf("case folder: a folder whose contents partly fail\n");
	make_dir(cat(s, "/folder"));
	make_file(cat(s, "/folder/good.txt"), "good 1");
	make_file(cat(s, "/folder/bad?1.txt"), "precious 2");
	make_dir(cat(s, "/folder/sub"));
	make_file(cat(s, "/folder/sub/good2.txt"), "good 2");
	make_file(cat(s, "/folder/sub/bad:2.txt"), "precious 3");
	const char* folderCase[] = { "folder", NULL };
	alerts = sAlerts;
	tracker_move(folderCase);
	check(sAlerts >= alerts + 2, "Tracker reported both failed copies");
	check(has_content(cat(s, "/folder/bad?1.txt"), "precious 2"),
		"the failed file is still in the source folder");
	check(has_content(cat(s, "/folder/sub/bad:2.txt"), "precious 3"),
		"the failed file is still in the source subfolder");
	check(has_content(cat(d, "/folder/good.txt"), "good 1"),
		"the good file was moved");
	check(has_content(cat(d, "/folder/sub/good2.txt"), "good 2"),
		"the good file of the subfolder was moved");
	check(!exists(cat(s, "/folder/good.txt"))
			&& !exists(cat(s, "/folder/sub/good2.txt")),
		"the moved files are gone from the source");

	// 3. A move without errors still removes the source.
	printf("case clean: a folder that moves without errors\n");
	make_dir(cat(s, "/clean"));
	make_file(cat(s, "/clean/a.txt"), "a");
	make_dir(cat(s, "/clean/sub"));
	make_file(cat(s, "/clean/sub/b.txt"), "b");
	make_file(cat(s, "/plain.txt"), "plain");
	const char* cleanCase[] = { "clean", "plain.txt", NULL };
	alerts = sAlerts;
	tracker_move(cleanCase);
	check(sAlerts == alerts, "no alert");
	check(has_content(cat(d, "/clean/a.txt"), "a")
			&& has_content(cat(d, "/clean/sub/b.txt"), "b")
			&& has_content(cat(d, "/plain.txt"), "plain"),
		"everything arrived");
	check(!exists(cat(s, "/clean")) && !exists(cat(s, "/plain.txt")),
		"the source is gone");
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
		BApplication("application/x-vnd.RenkuOS-MoveFailedCopyTest")
	{
	}

	virtual void ReadyToRun()
	{
		// The tests wait for Tracker's move task, and the alert clicker
		// needs the application lock: run them outside the app thread.
		resume_thread(spawn_thread(test_thread, "tests", B_NORMAL_PRIORITY,
			NULL));
	}
};


int
main(int argc, char** argv)
{
	if (argc != 3) {
		fprintf(stderr, "Usage: %s <source dir> <destination dir on FAT>\n",
			argv[0]);
		return 2;
	}
	sSource = argv[1];
	sDestination = argv[2];

	TestApp app;
	app.Run();
	return sFailures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the registrar's state other than the roster survives a
	registrar restart (after a crash):
	- the recent documents, folders and applications lists, including the
	  entries added since boot, in their order;
	- MIME database watchers;
	- clipboard watchers, and the clipboard itself;
	- package watchers.

	Kills the registrar, installs and removes a package in ~/config/packages,
	and changes the system clipboard: run it in a test system only. Needs a
	display.
*/


#include <Application.h>
#include <Clipboard.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <Looper.h>
#include <MimeType.h>
#include <Path.h>
#include <Roster.h>
#include <package/PackageRoster.h>

#include <RosterPrivate.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* kSignature
	= "application/x-vnd.RenkuOS-registrar-state-after-restart-test";
static const char* kRecentAppSignature = "application/x-vnd.Haiku-StyledEdit";
static const char* kPackageFile
	= "/boot/home/config/packages/renkuos_registrar_test-1-1-any.hpkg";

static int sResult = 1;


class Watcher : public BLooper {
public:
	Watcher()
		:
		BLooper("watcher"),
		fMime(0),
		fClipboard(0),
		fPackage(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case B_META_MIME_CHANGED:
				atomic_add(&fMime, 1);
				break;
			case B_CLIPBOARD_CHANGED:
				atomic_add(&fClipboard, 1);
				break;
			case B_PACKAGE_UPDATE:
				atomic_add(&fPackage, 1);
				break;
			default:
				BLooper::MessageReceived(message);
		}
	}

	int32	fMime;
	int32	fClipboard;
	int32	fPackage;
};


static team_id
find_team(const char* name, team_id except = -1)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (info.team != except && strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


static bool
wait_for(int32* counter, int32 before, bigtime_t timeout)
{
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		if (atomic_get(counter) > before)
			return true;
		snooze(100000);
	}
	return false;
}


static bool
has_ref(BMessage& refs, const entry_ref& ref)
{
	entry_ref found;
	for (int32 i = 0; refs.FindRef("refs", i, &found) == B_OK; i++) {
		if (found == ref)
			return true;
	}
	return false;
}


static bool
build_package()
{
	// an empty package, to have the package_daemon activate something
	return system("rm -rf /boot/home/laneD-pkg && "
		"mkdir -p /boot/home/laneD-pkg/data/renkuos_registrar_test && "
		"echo test > /boot/home/laneD-pkg/data/renkuos_registrar_test/README"
			" && cd /boot/home/laneD-pkg && "
		"printf 'name renkuos_registrar_test\\nversion 1-1\\n"
			"architecture any\\nsummary \"Registrar restart test\"\\n"
			"description \"An empty package for a test.\"\\n"
			"packager \"RenkuOS tests\"\\nvendor \"RenkuOS\"\\n"
			"licenses { \"MIT\" }\\ncopyrights { \"2026 RenkuOS\" }\\n"
			"provides { renkuos_registrar_test = 1-1 }\\n' > .PackageInfo && "
		"package create -q /boot/home/laneD-pkg.hpkg") == 0;
}


static int
run_test()
{
	int failures = 0;

	Watcher* watcher = new Watcher;
	watcher->Run();
	BMessenger target(watcher);

	// set up the state
	if (BMimeType::StartWatching(target) != B_OK
		|| be_clipboard->StartWatching(target) != B_OK
		|| BPackageKit::BPackageRoster().StartWatching(target,
			BPackageKit::B_WATCH_PACKAGE_INSTALLATION_LOCATIONS) != B_OK) {
		printf("FAIL: cannot start watching\n");
		return 1;
	}

	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "/boot/home/laneD-recent-document-%d.txt",
		(int)getpid());
	BFile(path, B_CREATE_FILE | B_WRITE_ONLY);
	entry_ref document;
	get_ref_for_path(path, &document);
	snprintf(path, sizeof(path), "/boot/home/laneD-recent-folder-%d",
		(int)getpid());
	create_directory(path, 0755);
	entry_ref folder;
	get_ref_for_path(path, &folder);
	entry_ref recentApp;
	be_roster->FindApp(kRecentAppSignature, &recentApp);

	be_roster->AddToRecentDocuments(&document, kSignature);
	be_roster->AddToRecentFolders(&folder, kSignature);
	BRoster::Private().AddToRecentApps(kRecentAppSignature);

	if (!build_package()) {
		printf("FAIL: cannot build the test package\n");
		return 1;
	}

	// restart the registrar
	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}
	kill(registrar, SIGKILL);
	printf("killed the registrar (team %d)\n", (int)registrar);
	team_id restarted = -1;
	bigtime_t start = system_time();
	while (system_time() - start < 30000000) {
		restarted = find_team("servers/registrar", registrar);
		if (restarted >= 0)
			break;
		snooze(100000);
	}
	if (restarted < 0) {
		printf("FAIL: the registrar was not restarted\n");
		return 1;
	}
	printf("the registrar was restarted as team %d\n", (int)restarted);
	snooze(3000000);

	// the recent lists
	BMessage refs;
	be_roster->GetRecentDocuments(&refs, 20);
	if (has_ref(refs, document))
		printf("ok: the recent document is still in the list\n");
	else {
		printf("FAIL: the recent document is gone\n");
		failures++;
	}
	refs.MakeEmpty();
	be_roster->GetRecentFolders(&refs, 20);
	if (has_ref(refs, folder))
		printf("ok: the recent folder is still in the list\n");
	else {
		printf("FAIL: the recent folder is gone\n");
		failures++;
	}
	refs.MakeEmpty();
	be_roster->GetRecentApps(&refs, 20);
	entry_ref first;
	if (refs.FindRef("refs", 0, &first) == B_OK && first == recentApp)
		printf("ok: StyledEdit is still the most recent application\n");
	else {
		printf("FAIL: StyledEdit is not the most recent application (%s)\n",
			refs.FindRef("refs", 0, &first) == B_OK ? first.name : "none");
		failures++;
	}

	// MIME watcher
	char type[B_MIME_TYPE_LENGTH];
	snprintf(type, sizeof(type), "application/x-vnd.renkuos-restart-test-%d",
		(int)getpid());
	int32 before = atomic_get(&watcher->fMime);
	BMimeType mimeType(type);
	mimeType.Install();
	if (wait_for(&watcher->fMime, before, 5000000))
		printf("ok: the MIME watcher was told about a new type\n");
	else {
		printf("FAIL: the MIME watcher was not told about a new type\n");
		failures++;
	}
	mimeType.Delete();

	// clipboard watcher, and the clipboard
	before = atomic_get(&watcher->fClipboard);
	char text[64];
	snprintf(text, sizeof(text), "registrar restart test %d", (int)getpid());
	status_t status = B_ERROR;
	if (be_clipboard->Lock()) {
		be_clipboard->Clear();
		be_clipboard->Data()->AddData("text/plain", B_MIME_TYPE, text,
			strlen(text));
		status = be_clipboard->Commit();
		be_clipboard->Unlock();
	}
	if (status != B_OK) {
		printf("FAIL: cannot write the clipboard: %s\n", strerror(status));
		failures++;
	}
	if (wait_for(&watcher->fClipboard, before, 5000000))
		printf("ok: the clipboard watcher was told about a change\n");
	else {
		printf("FAIL: the clipboard watcher was not told about a change\n");
		failures++;
	}
	BClipboard other("system");
	const char* data = NULL;
	ssize_t size = 0;
	if (other.Lock()) {
		other.Data()->FindData("text/plain", B_MIME_TYPE,
			(const void**)&data, &size);
		bool same = data != NULL && size == (ssize_t)strlen(text)
			&& memcmp(data, text, size) == 0;
		other.Unlock();
		if (same)
			printf("ok: the clipboard works\n");
		else {
			printf("FAIL: the clipboard doesn't have what was written\n");
			failures++;
		}
	}

	// package watcher
	before = atomic_get(&watcher->fPackage);
	system("cp /boot/home/laneD-pkg.hpkg " "/boot/home/config/packages/"
		"renkuos_registrar_test-1-1-any.hpkg");
	if (wait_for(&watcher->fPackage, before, 20000000))
		printf("ok: the package watcher was told about a new package\n");
	else {
		printf("FAIL: the package watcher was not told about a new package\n");
		failures++;
	}
	unlink(kPackageFile);
	snooze(3000000);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication(kSignature)
	{
	}

	virtual void ReadyToRun()
	{
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(thread);
	}

private:
	static status_t _Run(void*)
	{
		sResult = run_test();
		_exit(sResult);
		return B_OK;
	}
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	TestApplication app;
	app.Run();
	return sResult;
}

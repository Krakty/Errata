/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test for the state of a BBitmap that could not be created
	because the app_server was gone, or was being restarted.

	- When the app_server did not answer the request at all, the error was
	  dropped: InitCheck() returned B_OK for a bitmap without any data, and
	  Bits() returned NULL.
	- When the app_server answered but its memory could not be mapped,
	  InitCheck() failed and Bits() returned NULL, but BitsLength() still
	  returned the size of the data. Deskbar crashed over that: it filled a
	  team icon, BitsLength() bytes of it, when the icon could not be loaded
	  into it.

	Creates bitmaps all the time in two threads, kills the app_server a
	number of times (the launch_daemon restarts it), and checks every
	bitmap: one that is valid has data, and one that is not has neither
	data nor a length. Bitmaps have to be valid again after each restart.

	What becomes of the bitmaps that exist across a restart is checked as
	well: one that was valid before is reconnected to the new app_server
	and keeps its data. One that could not be created while there was no
	app_server stays invalid, without data (its owner was told so by
	InitCheck(), and has to create it again); it is not made valid behind
	the owner's back.

	Usage: BitmapAppServerRestartTest [<kills>]
	Run it on a system with a display. It kills the app_server.
*/


#include <Application.h>
#include <Bitmap.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static int sKills = 5;
static int sResult = 1;
static bool sQuit = false;
static int32 sValid = 0;
static int32 sInvalid = 0;
static int32 sValidWithoutData = 0;
static int32 sInvalidWithLength = 0;
static int32 sNoneFailed = 0;


static team_id
app_server_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "servers/app_server") != NULL)
			return info.team;
	}
	return -1;
}


static status_t
create_bitmaps(void*)
{
	while (!sQuit) {
		BBitmap* bitmap = new BBitmap(BRect(0, 0, 31, 31), B_RGBA32);
		if (bitmap->InitCheck() == B_OK) {
			if (bitmap->Bits() == NULL || (size_t)bitmap->BitsLength() < 32 * 32 * 4)
				atomic_add(&sValidWithoutData, 1);
			else {
				memset(bitmap->Bits(), 0, bitmap->BitsLength());
				atomic_add(&sValid, 1);
			}
		} else {
			if (bitmap->BitsLength() != 0)
				atomic_add(&sInvalidWithLength, 1);
			atomic_add(&sInvalid, 1);
			snooze(1000);
		}
		delete bitmap;
	}
	return B_OK;
}


static status_t
run_test(void*)
{
	for (int i = 0; i < 2; i++) {
		thread_id thread = spawn_thread(create_bitmaps, "bitmaps",
			B_NORMAL_PRIORITY, NULL);
		resume_thread(thread);
	}
	snooze(500000);
	if (atomic_get(&sValid) == 0) {
		printf("FAIL: no bitmap could be created at all\n");
		return 1;
	}

	for (int kill = 1; kill <= sKills; kill++) {
		team_id server = app_server_team();
		if (server < 0) {
			printf("FAIL: there is no app_server before kill %d\n", kill);
			return 1;
		}
		BBitmap* kept = new BBitmap(BRect(0, 0, 63, 63), B_RGBA32);
		if (kept->InitCheck() != B_OK) {
			printf("FAIL: no bitmap before kill %d\n", kill);
			return 1;
		}
		memset(kept->Bits(), 0x5a, kept->BitsLength());

		::kill(server, SIGKILL);

		// The launch_daemon restarts a service that keeps ending after a
		// delay that doubles each time, up to a minute.
		bigtime_t start = system_time();
		team_id restarted = -1;
		BBitmap* failed = NULL;
		while (system_time() - start < 180000000) {
			restarted = app_server_team();
			if (restarted >= 0 && restarted != server)
				break;
			if (failed == NULL) {
				failed = new BBitmap(BRect(0, 0, 63, 63), B_RGBA32);
				if (failed->InitCheck() == B_OK) {
					delete failed;
					failed = NULL;
				}
			}
			snooze(20000);
		}
		if (restarted < 0 || restarted == server) {
			printf("FAIL: the app_server (team %d) was not restarted, kill "
				"%d\n", (int)server, kill);
			return 1;
		}
		bigtime_t killed = start;
		start = system_time();

		// bitmaps are created again once the application has reconnected
		bool created = false;
		while (!created && system_time() - start < 60000000) {
			int32 before = atomic_get(&sValid);
			snooze(200000);
			created = atomic_get(&sValid) > before;
		}
		if (!created) {
			printf("FAIL: kill %d: no valid bitmap within 60 s of the "
				"restart\n", kill);
			return 1;
		}
		printf("ok: kill %d: bitmaps are created again after %.1f s\n", kill,
			(system_time() - killed) / 1000000.0);

		// the bitmap from before the restart
		bool intact = kept->InitCheck() == B_OK && kept->Bits() != NULL
			&& (size_t)kept->BitsLength() >= 64 * 64 * 4;
		for (size_t i = 0; intact && i < (size_t)kept->BitsLength(); i++)
			intact = ((uint8*)kept->Bits())[i] == 0x5a;
		if (!intact) {
			printf("FAIL: kill %d: the bitmap from before the restart is "
				"not valid anymore, or lost its data\n", kill);
			return 1;
		}
		delete kept;

		// the one that could not be created in between
		if (failed == NULL) {
			atomic_add(&sNoneFailed, 1);
		} else {
			if (failed->InitCheck() == B_OK || failed->Bits() != NULL
				|| failed->BitsLength() != 0) {
				printf("FAIL: kill %d: the bitmap that could not be "
					"created changed after the restart: %s, data %p, %d "
					"bytes\n", kill, strerror(failed->InitCheck()),
					failed->Bits(), (int)failed->BitsLength());
				return 1;
			}
			delete failed;
			printf("ok: kill %d: the bitmap that could not be created "
				"stayed invalid\n", kill);
		}
		snooze(1000000);
	}

	sQuit = true;
	snooze(100000);
	printf("%d valid bitmaps, %d that could not be created\n",
		(int)atomic_get(&sValid), (int)atomic_get(&sInvalid));

	int failures = 0;
	if (atomic_get(&sValidWithoutData) != 0) {
		printf("FAIL: %d bitmaps were valid (InitCheck() == B_OK) without "
			"data\n", (int)atomic_get(&sValidWithoutData));
		failures++;
	}
	if (atomic_get(&sInvalidWithLength) != 0) {
		printf("FAIL: %d bitmaps that could not be created had a "
			"BitsLength()\n", (int)atomic_get(&sInvalidWithLength));
		failures++;
	}
	if (atomic_get(&sNoneFailed) != 0) {
		printf("note: after %d of the kills no bitmap failed in the test's "
			"own thread: a failed bitmap was not checked there\n",
			(int)atomic_get(&sNoneFailed));
	}
	if (atomic_get(&sInvalid) == 0) {
		printf("note: every bitmap could be created: the failure paths "
			"were not exercised\n");
	}

	sResult = failures == 0 ? 0 : 1;
	return sResult;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-bitmap-server-restart-test")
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
		run_test(NULL);
		printf("%s\n", sResult == 0 ? "PASS" : "FAIL");
		_exit(sResult);
		return B_OK;
	}
};


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1)
		sKills = atoi(argv[1]);

	TestApplication app;
	app.Run();
	return sResult;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the roster is rebuilt when the registrar is restarted.
	A restarted registrar started with an empty roster: running
	applications vanished from it (Deskbar's list, be_roster lookups,
	single-launch checks), and roster watchers (Deskbar) got no more
	notifications.

	Registers itself as an application and as a roster watcher, kills the
	registrar, waits for the launch_daemon to restart it, then checks that
	- this application is in the roster again,
	- Tracker and Deskbar are in the roster again, if they ran before,
	- the roster watcher gets B_SOME_APP_LAUNCHED for a newly launched app.

	Kills the registrar: run it in a test system only.
*/


#include <Application.h>
#include <Roster.h>

#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>


static const char* kSignature
	= "application/x-vnd.RenkuOS-roster-after-registrar-restart-test";


static team_id
find_team(const char* name)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication(kSignature),
		fLaunchedSem(create_sem(0, "launched")),
		fResult(1)
	{
	}

	virtual void ReadyToRun()
	{
		be_roster->StartWatching(BMessenger(this), B_REQUEST_LAUNCHED);
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			this);
		resume_thread(thread);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == B_SOME_APP_LAUNCHED) {
			const char* signature;
			if (message->FindString("be:signature", &signature) == B_OK
				&& strcasecmp(signature, "application/x-vnd.Haiku-About")
					== 0) {
				release_sem(fLaunchedSem);
			}
			return;
		}
		BApplication::MessageReceived(message);
	}

	int Result() const { return fResult; }

private:
	static status_t _Run(void* data)
	{
		TestApplication* app = (TestApplication*)data;
		app->fResult = app->_Test();
		_exit(app->fResult);
		return B_OK;
	}

	int _Test()
	{
		int failures = 0;
		bool trackerRan = be_roster->IsRunning("application/x-vnd.Be-TRAK");
		bool deskbarRan = be_roster->IsRunning("application/x-vnd.Be-TSKB");
		if (!be_roster->IsRunning(kSignature)) {
			printf("FAIL: not registered to begin with\n");
			return 1;
		}

		team_id registrar = find_team("servers/registrar");
		if (registrar < 0) {
			printf("FAIL: no registrar\n");
			return 1;
		}
		kill(registrar, SIGKILL);
		printf("killed the registrar (team %d)\n", (int)registrar);

		bigtime_t start = system_time();
		team_id restarted = -1;
		while (system_time() - start < 30000000) {
			restarted = find_team("servers/registrar");
			if (restarted >= 0 && restarted != registrar)
				break;
			restarted = -1;
			snooze(100000);
		}
		if (restarted < 0) {
			printf("FAIL: the registrar was not restarted\n");
			return 1;
		}
		printf("the registrar was restarted as team %d\n", (int)restarted);

		// give the applications time to register again
		start = system_time();
		while (system_time() - start < 10000000
			&& !be_roster->IsRunning(kSignature)) {
			snooze(200000);
		}
		snooze(1000000);

		if (be_roster->IsRunning(kSignature))
			printf("ok: this application is in the roster again\n");
		else {
			printf("FAIL: this application is not in the roster\n");
			failures++;
		}
		if (trackerRan) {
			if (be_roster->IsRunning("application/x-vnd.Be-TRAK"))
				printf("ok: Tracker is in the roster again\n");
			else {
				printf("FAIL: Tracker is not in the roster\n");
				failures++;
			}
		}
		if (deskbarRan) {
			if (be_roster->IsRunning("application/x-vnd.Be-TSKB"))
				printf("ok: Deskbar is in the roster again\n");
			else {
				printf("FAIL: Deskbar is not in the roster\n");
				failures++;
			}
		}

		// the roster watcher must be told about new applications
		team_id about = -1;
		be_roster->Launch("application/x-vnd.Haiku-About", (BMessage*)NULL,
			&about);
		if (acquire_sem_etc(fLaunchedSem, 1, B_RELATIVE_TIMEOUT, 10000000)
				== B_OK) {
			printf("ok: the roster watcher was told about a launch\n");
		} else {
			printf("FAIL: the roster watcher was not told about a launch\n");
			failures++;
		}
		if (about >= 0)
			kill(about, SIGKILL);

		printf("%s\n", failures == 0 ? "PASS" : "FAIL");
		return failures == 0 ? 0 : 1;
	}

private:
	sem_id	fLaunchedSem;
	int		fResult;
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	TestApplication app;
	app.Run();
	return app.Result();
}

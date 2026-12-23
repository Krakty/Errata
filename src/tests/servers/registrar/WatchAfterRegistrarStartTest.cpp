/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	What a registrar that starts does for an application whose
	BRoster::StartWatching() failed because there was no registrar at that
	moment: its watcher was never registered, so it cannot be registered
	"again" by the application kit when the registrar is back.

	(An application cannot be started without a registrar at all:
	BApplication does not initialize then. What can happen is that the
	registrar ends between the application's registration and its
	StartWatching(), which is what this test does to itself: it kills the
	registrar in its constructor, right before it starts watching.)

	The registrar finds the running applications by the names of their
	ports, not by what they had registered, so such an application is sent
	B_REG_REGISTRAR_RESTARTED like every other one. That message is the
	moment to start watching: this test does so, and reports whether it
	was told and whether it then sees an application start. It says how
	its first StartWatching() went: only a run where that failed shows
	anything ("NOT RUN" otherwise).

	It starts DeskCalc itself, 5 seconds after it was told about the
	registrar, and ends after 60 seconds, or 10 seconds after it saw
	DeskCalc start.

	Usage: WatchAfterRegistrarStartTest
	Kills the registrar: run it on a test system only.
*/


#include <Application.h>
#include <Roster.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <RegistrarDefs.h>


static const uint32 kMsgLaunch = 'lnch';
static const uint32 kMsgEnd = 'end_';

static bigtime_t sStart;


static double
now()
{
	return (system_time() - sStart) / 1000000.0;
}


struct delayed {
	uint32		what;
	bigtime_t	delay;
};


static status_t
post_thread(void* data)
{
	delayed* post = (delayed*)data;
	snooze(post->delay);
	be_app_messenger.SendMessage(post->what);
	delete post;
	return B_OK;
}


static void
post_later(uint32 what, bigtime_t delay)
{
	delayed* post = new delayed;
	post->what = what;
	post->delay = delay;
	resume_thread(spawn_thread(post_thread, "post", B_NORMAL_PRIORITY, post));
}


static team_id
registrar_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "servers/registrar") != NULL)
			return info.team;
	}
	return -1;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-watch-after-start-test"),
		fFirstWatchFailed(false),
		fWatching(false),
		fNotified(0),
		fSawLaunch(false)
	{
		team_id registrar = registrar_team();
		kill(registrar, SIGKILL);
		status_t status = be_roster->StartWatching(be_app_messenger);
		printf("%.1f s: killed the registrar (team %d); first "
			"StartWatching(): %s\n", now(), (int)registrar,
			strerror(status));
		fFirstWatchFailed = status != B_OK;
		fWatching = status == B_OK;
		post_later(kMsgEnd, 60000000);
	}

	virtual void DispatchMessage(BMessage* message, BHandler* handler)
	{
		bool restarted = message->what == BPrivate::B_REG_REGISTRAR_RESTARTED
			&& handler == this;

		BApplication::DispatchMessage(message, handler);

		if (!restarted)
			return;

		fNotified++;
		printf("%.1f s: told that a registrar has started (%d)\n", now(),
			fNotified);
		if (!fWatching) {
			status_t status = be_roster->StartWatching(be_app_messenger);
			printf("%.1f s: StartWatching() now: %s\n", now(),
				strerror(status));
			fWatching = status == B_OK;
		}
		if (fNotified == 1)
			post_later(kMsgLaunch, 5000000);
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case kMsgLaunch:
				printf("%.1f s: starting DeskCalc\n", now());
				system("/system/apps/DeskCalc > /dev/null 2>&1 &");
				break;

			case B_SOME_APP_LAUNCHED:
			{
				const char* signature = message->GetString("be:signature",
					"");
				if (strcasecmp(signature, "application/x-vnd.Haiku-DeskCalc")
						!= 0) {
					break;
				}
				printf("%.1f s: saw DeskCalc start\n", now());
				if (!fSawLaunch)
					post_later(kMsgEnd, 10000000);
				fSawLaunch = true;
				break;
			}

			case kMsgEnd:
				system("kill -9 $(ps | grep apps/DeskCalc | grep -v grep "
					"| awk '{print $(NF-3)}') 2> /dev/null");
				if (!fFirstWatchFailed) {
					printf("NOT RUN: the first StartWatching() worked: "
						"there was a registrar\n");
					exit(2);
				}
				if (fNotified == 0) {
					printf("FAIL: was not told that a registrar started\n");
					exit(1);
				}
				if (!fSawLaunch) {
					printf("FAIL: was told, but did not see DeskCalc "
						"start\n");
					exit(1);
				}
				printf("PASS\n");
				exit(0);

			default:
				BApplication::MessageReceived(message);
				break;
		}
	}

private:
			bool				fFirstWatchFailed;
			bool				fWatching;
			int					fNotified;
			bool				fSawLaunch;
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	sStart = system_time();

	TestApplication app;
	printf("%.1f s: the application is set up\n", now());
	app.Run();
	return 1;
}

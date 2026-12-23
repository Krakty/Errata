/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test for an application that hangs when the app_server is
	restarted while other threads of it talk to the app_server.

	All threads of an application share its connection to the app_server
	(AppServerLink). When the app_server had been restarted, the
	application's main thread replaced that connection without keeping the
	other threads out. A thread that asked the app_server something at that
	moment sent its request to the new app_server's main port, and took the
	reply to the main thread's AS_CREATE_APP from the shared reply port: the
	main thread then waited for that reply forever, in
	BApplication::_ConnectToServer(), and the application was dead.

	Has several threads ask the app_server something all the time, kills the
	app_server a number of times (the launch_daemon restarts it), and checks
	after each kill that the threads get answers from the new app_server and
	that the application's main thread still handles messages.

	Usage: AppServerReconnectRaceTest [<kills>]
	Run it on a system with a display. It kills the app_server.
*/


#include <Application.h>
#include <Message.h>
#include <Messenger.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


static const uint32 kMsgPing = 'ping';
static const int kAskerCount = 4;

static int sKills = 5;
static int sResult = 1;
static int32 sAnswers = 0;
static bool sQuit = false;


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
ask_server(void*)
{
	while (!sQuit) {
		int32 count = 0;
		{
			BPrivate::AppServerLink link;
			link.StartMessage(AS_GET_WORKSPACE_LAYOUT);

			int32 code;
			if (link.FlushWithReply(code) == B_OK && code == B_OK
				&& link.Read<int32>(&count) == B_OK && count > 0) {
				// the number of columns
				atomic_add(&sAnswers, 1);
			}
		}
		if (count <= 0)
			snooze(2000);
	}
	return B_OK;
}


static bool
main_thread_answers()
{
	BMessage ping(kMsgPing);
	BMessage reply;
	return be_app_messenger.SendMessage(&ping, &reply, 2000000LL, 2000000LL)
			== B_OK
		&& reply.what == kMsgPing;
}


static status_t
run_test(void*)
{
	for (int i = 0; i < kAskerCount; i++) {
		thread_id thread = spawn_thread(ask_server, "asker",
			B_NORMAL_PRIORITY, NULL);
		resume_thread(thread);
	}
	snooze(500000);

	if (atomic_get(&sAnswers) == 0 || !main_thread_answers()) {
		printf("FAIL: no answers from the app_server, or from the "
			"application\n");
		return 1;
	}

	for (int kill = 1; kill <= sKills; kill++) {
		team_id server = app_server_team();
		if (server < 0) {
			printf("FAIL: there is no app_server before kill %d\n", kill);
			return 1;
		}
		::kill(server, SIGKILL);

		// the restarted app_server
		// The launch_daemon restarts a service that keeps ending after a
		// delay that doubles each time, up to a minute.
		bigtime_t start = system_time();
		team_id restarted = -1;
		while (system_time() - start < 90000000) {
			restarted = app_server_team();
			if (restarted >= 0 && restarted != server)
				break;
			snooze(20000);
		}
		if (restarted < 0 || restarted == server) {
			printf("FAIL: the app_server (team %d) was not restarted, kill "
				"%d\n", (int)server, kill);
			return 1;
		}
		bigtime_t killed = start;
		start = system_time();

		// The threads get answers again once the application has
		// reconnected, and its main thread handles messages.
		bool answers = false;
		bool alive = false;
		while (system_time() - start < 60000000) {
			if (!answers) {
				int32 before = atomic_get(&sAnswers);
				snooze(200000);
				answers = atomic_get(&sAnswers) > before;
				continue;
			}
			alive = main_thread_answers();
			if (alive)
				break;
		}

		if (!answers || !alive) {
			printf("FAIL: kill %d (app_server team %d, now %d): %s\n", kill,
				(int)server, (int)restarted, !answers
					? "no answers from the new app_server within 60 s"
					: "the application's main thread does not answer");
			return 1;
		}
		printf("ok: kill %d: reconnected to the app_server (team %d) after "
			"%.1f s\n", kill, (int)restarted,
			(system_time() - killed) / 1000000.0);

		snooze(1000000);
	}

	sResult = 0;
	return 0;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-app-server-reconnect-test")
	{
	}

	virtual void ReadyToRun()
	{
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(thread);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == kMsgPing) {
			message->SendReply(kMsgPing);
			return;
		}
		BApplication::MessageReceived(message);
	}

private:
	static status_t _Run(void*)
	{
		run_test(NULL);
		printf("%s\n", sResult == 0 ? "PASS" : "FAIL");
		// The main thread may be the one that hangs: don't wait for it.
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

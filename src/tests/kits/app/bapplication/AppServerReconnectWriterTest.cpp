/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test for an application that never reconnects to a restarted
	app_server because one of its threads is blocked writing to the old one.

	The port an application sends its requests to belongs to the
	application's team (the app_server hands it over), so it survives the
	app_server. It holds 50 messages. Requests that do not wait for a reply
	(showing, hiding and obscuring the cursor, deleting a bitmap, ...) are
	just written to it, with the application's connection locked. After the
	app_server died nobody reads the port: the 51st such request blocked
	forever, with the connection locked.
	- If that was another thread, the main thread waited for the connection
	  forever when it wanted to reconnect to the new app_server.
	- If it was the main thread itself, it never got to the message that
	  tells it about the new app_server.

	Sends such requests all the time, from another thread ("thread") or from
	the main thread ("main"), kills the app_server a number of times (the
	launch_daemon restarts it), and checks after each kill that the sender
	goes on within 10 seconds of the kill, and that within 20 seconds of
	the new app_server being there the main thread handles messages and a
	thread gets an answer from the new app_server.

	Usage: AppServerReconnectWriterTest thread|main [<kills>]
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
static const uint32 kMsgWrite = 'writ';

// how long the launch_daemon may take to start the app_server again: it
// delays the restart of a service that keeps ending by up to a minute
static const bigtime_t kRestartLimit = 180000000;
static const bigtime_t kWriterLimit = 10000000;
static const bigtime_t kReconnectLimit = 20000000;

static bool sMainWrites = false;
static int sKills = 3;
static int sResult = 1;
static int32 sWrites = 0;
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


//!	Requests that are sent without waiting for a reply.
static void
write_requests(int count)
{
	for (int i = 0; i < count; i++) {
		be_app->ObscureCursor();
		atomic_add(&sWrites, 1);
	}
}


static status_t
writer(void*)
{
	while (!sQuit) {
		write_requests(10);
		snooze(1000);
	}
	return B_OK;
}


static status_t
asker(void*)
{
	while (!sQuit) {
		int32 count = 0;
		{
			BPrivate::AppServerLink link;
			link.StartMessage(AS_GET_WORKSPACE_LAYOUT);

			int32 code;
			if (link.FlushWithReply(code) == B_OK && code == B_OK
				&& link.Read<int32>(&count) == B_OK && count > 0) {
				atomic_add(&sAnswers, 1);
			}
		}
		snooze(count > 0 ? 20000 : 2000);
	}
	return B_OK;
}


static bool
main_thread_answers()
{
	BMessage ping(kMsgPing);
	BMessage reply;
	return be_app_messenger.SendMessage(&ping, &reply, 1000000LL, 1000000LL)
			== B_OK
		&& reply.what == kMsgPing;
}


//!	Whether \a counter grows within \a timeout.
static bool
grows(int32* counter, bigtime_t timeout)
{
	int32 before = atomic_get(counter);
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		snooze(50000);
		if (atomic_get(counter) > before)
			return true;
	}
	return false;
}


static status_t
run_test(void*)
{
	if (sMainWrites)
		be_app_messenger.SendMessage(kMsgWrite);
	else
		resume_thread(spawn_thread(writer, "writer", B_NORMAL_PRIORITY, NULL));
	resume_thread(spawn_thread(asker, "asker", B_NORMAL_PRIORITY, NULL));

	if (!grows(&sAnswers, 5000000) || !grows(&sWrites, 5000000)
		|| !main_thread_answers()) {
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
		bigtime_t killed = system_time();

		// The port is full after 50 requests. Give the sender the time to
		// get there, then it has to go on (its requests fail).
		snooze(500000);
		bool writes = grows(&sWrites, kWriterLimit);

		team_id restarted = -1;
		while (system_time() - killed < kRestartLimit) {
			restarted = app_server_team();
			if (restarted >= 0 && restarted != server)
				break;
			snooze(20000);
		}
		if (restarted < 0 || restarted == server) {
			printf("NOT RUN: the app_server (team %d) was not restarted "
				"within %d s, kill %d\n", (int)server,
				(int)(kRestartLimit / 1000000), kill);
			return 1;
		}
		bigtime_t restartedAt = system_time();

		if (!writes) {
			printf("FAIL: kill %d: the %s is blocked sending to the dead "
				"app_server (team %d)\n", kill,
				sMainWrites ? "main thread" : "writer thread", (int)server);
			return 1;
		}

		// A thread gets answers once the application has reconnected, the
		// main thread handles messages, and the sender still goes on.
		bool answers = false;
		bool alive = false;
		while (system_time() - restartedAt < kReconnectLimit) {
			if (!answers)
				answers = grows(&sAnswers, 200000);
			if (!alive)
				alive = main_thread_answers();
			if (answers && alive)
				break;
		}
		writes = grows(&sWrites, 2000000);

		if (!answers || !alive || !writes) {
			printf("FAIL: kill %d (app_server team %d, now %d): %s within "
				"%d s of the new app_server\n", kill, (int)server,
				(int)restarted, !alive
					? "the application's main thread does not answer"
					: !answers ? "no answers from the new app_server"
					: "the sender does not go on",
				(int)(kReconnectLimit / 1000000));
			return 1;
		}
		printf("ok: kill %d: app_server (team %d) back after %.1f s, "
			"reconnected %.1f s later\n", kill, (int)restarted,
			(restartedAt - killed) / 1000000.0,
			(system_time() - restartedAt) / 1000000.0);

		snooze(1000000);
	}

	sResult = 0;
	return 0;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-app-server-writer-test")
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
		switch (message->what) {
			case kMsgPing:
				message->SendReply(kMsgPing);
				break;

			case kMsgWrite:
				// between the other messages of this thread, as an
				// application that draws or tracks the mouse would
				write_requests(10);
				snooze(1000);
				if (!sQuit)
					PostMessage(kMsgWrite);
				break;

			default:
				BApplication::MessageReceived(message);
				break;
		}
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
	if (argc < 2 || (strcmp(argv[1], "thread") != 0
			&& strcmp(argv[1], "main") != 0)) {
		fprintf(stderr, "usage: %s thread|main [<kills>]\n", argv[0]);
		return 2;
	}
	sMainWrites = strcmp(argv[1], "main") == 0;
	if (argc > 2)
		sKills = atoi(argv[2]);

	TestApplication app;
	app.Run();
	return sResult;
}

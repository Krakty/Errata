/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a shutdown in progress survives a registrar restart: a
	registrar that died during a shutdown left the system half shut down,
	and its successor knew nothing about the shutdown.

	Starts an application that doesn't answer quit requests, and asks for
	a reboot without confirmation: the shutdown then waits for that
	application. Kills the registrar, and checks that the restarted
	registrar reports the shutdown as in progress.

	The test itself is no application, so it isn't asked to quit.
	Afterwards, the shutdown is called off by removing the registrar's
	shutdown state and killing the registrar once more (then the blocking
	application), so that the system stays up.

	Needs a display. Run it in a test system only.
*/


#include <Application.h>
#include <Path.h>
#include <FindDirectory.h>
#include <Roster.h>

#include <RosterPrivate.h>

#include <image.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


extern char** environ;


static const char* kBlockerSignature
	= "application/x-vnd.RenkuOS-shutdown-blocker";


class Blocker : public BApplication {
public:
	Blocker()
		:
		BApplication(kBlockerSignature)
	{
	}

	virtual void DispatchMessage(BMessage* message, BHandler* handler)
	{
		if (message->what == B_QUIT_REQUESTED && handler == this) {
			// Never answer (keep the message: a deleted message would
			// answer B_NO_REPLY), so the shutdown waits for us, but stay
			// responsive otherwise, to register with a restarted registrar.
			DetachCurrentMessage();
			return;
		}
		BApplication::DispatchMessage(message, handler);
	}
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


static team_id
restart_registrar()
{
	team_id registrar = find_team("servers/registrar");
	if (registrar < 0)
		return -1;
	kill(registrar, SIGKILL);
	bigtime_t start = system_time();
	while (system_time() - start < 30000000) {
		team_id restarted = find_team("servers/registrar", registrar);
		if (restarted >= 0)
			return restarted;
		snooze(100000);
	}
	return -1;
}


static bool
shutdown_in_progress()
{
	// a new BRoster, to talk to the current registrar
	BRoster roster;
	bool inProgress = false;
	if (BRoster::Private(roster).IsShutDownInProgress(&inProgress) != B_OK)
		return false;
	return inProgress;
}


static void
call_off_shutdown(team_id blocker)
{
	BPath path;
	if (find_directory(B_SYSTEM_VAR_DIRECTORY, &path) == B_OK
		&& path.Append("registrar_shutdown_state") == B_OK) {
		unlink(path.Path());
	}
	restart_registrar();
	kill(blocker, SIGKILL);
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1 && strcmp(argv[1], "--blocker") == 0) {
		Blocker blocker;
		blocker.Run();
		return 0;
	}

	const char* args[] = { argv[0], "--blocker", NULL };
	thread_id blocker = load_image(2, args, (const char**)environ);
	if (blocker < 0) {
		printf("FAIL: cannot start the blocking application\n");
		return 1;
	}
	resume_thread(blocker);
	snooze(3000000);

	// (this is no application, so it isn't asked to quit)
	status_t status = BRoster::Private().ShutDown(true, false, false);
	if (status != B_OK) {
		printf("FAIL: cannot start the shutdown: %s\n", strerror(status));
		kill(blocker, SIGKILL);
		return 1;
	}
	snooze(2000000);
	if (!shutdown_in_progress()) {
		printf("FAIL: the shutdown isn't in progress\n");
		kill(blocker, SIGKILL);
		return 1;
	}
	printf("ok: the reboot waits for the blocking application\n");

	team_id restarted = restart_registrar();
	if (restarted < 0) {
		printf("FAIL: the registrar was not restarted\n");
		kill(blocker, SIGKILL);
		return 1;
	}
	printf("the registrar was restarted as team %d\n", (int)restarted);

	// the restarted registrar resumes the shutdown after a few seconds
	bool inProgress = false;
	bigtime_t start = system_time();
	while (!inProgress && system_time() - start < 15000000) {
		snooze(500000);
		inProgress = shutdown_in_progress();
	}

	call_off_shutdown(blocker);

	if (!inProgress) {
		printf("FAIL: the restarted registrar doesn't know about the "
			"reboot in progress\n");
		return 1;
	}
	printf("ok: the restarted registrar resumed the reboot\n");
	printf("PASS\n");
	return 0;
}

/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The launch_daemon acts on some requests only for those who may make
	them, going by who has sent the message (as the kernel reports it), not
	by what the message says:

	- the launch_daemon of a session registers itself, for its own user;
	- root starts a session;
	- the registrar (and the daemon itself) reports the end of a team and
	  the applications that were launched;
	- root and the user they belong to start, stop, enable and disable jobs
	  and targets; anybody may ask for an enabled service to run;
	- events are registered, notified and removed by root, and those of a
	  running job of the system launch_daemon by that job only.

	The test makes each kind of request as somebody who may make it, and
	checks that it is granted, and as somebody who may not (another user,
	or root from the wrong team), and checks that it is refused with
	B_PERMISSION_DENIED and that nothing has changed. For what only the
	boot does (autologin starts the session, the user launch_daemon
	registers, the app_server and the mount_server notify their events),
	the session that runs is the evidence.

	Run it as root in the desktop session of a test system: it disables and
	enables jobs for a moment, and kills the power_daemon once.

	Usage: launch_daemon_sender_test
*/


#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>
#include <StringList.h>

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <LaunchDaemonDefs.h>
#include <MessengerPrivate.h>
#include <system_info.h>
#include <TokenSpace.h>


using namespace BPrivate;


static const char* const kIdleService = "x-vnd.haiku-midi_server";
static const char* const kRunningService = "x-vnd.haiku-power_daemon";
static const char* const kEventOwnerJob = "x-vnd.haiku-mount_server";
static const char* const kSessionJob = "x-vnd.be-tskb";
static const char* const kOneShotJob = "x-vnd.haiku-cddb_lookup";

static int sFailures = 0;
static BMessenger sDaemon;
static team_id sDaemonTeam = -1;
static port_id sDaemonPort = -1;
static uid_t sOtherUser;
static uid_t sThirdUser;


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: ", ok ? "ok" : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	if (!ok)
		sFailures++;
}


/*!	Sends \a message to the launch_daemon as this process.
	\return The code of the reply, or the error of sending.
*/
static status_t
send(BMessage& message, BMessage* _reply = NULL)
{
	BMessage reply;
	status_t status = sDaemon.SendMessage(&message, &reply, 5000000LL,
		20000000LL);
	if (status == B_OK)
		status = reply.what;
	if (_reply != NULL)
		*_reply = reply;
	return status;
}


/*!	Sends \a message as \a user: in a child that has become that user, if
	it is not root.
*/
static status_t
send_as(uid_t user, BMessage& message)
{
	if (user == 0)
		return send(message);

	int fds[2];
	if (pipe(fds) != 0)
		return errno;

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		close(fds[0]);
		status_t status = B_ERROR;
		if (setgid(user) == 0 && setuid(user) == 0)
			status = send(message);
		write(fds[1], &status, sizeof(status));
		_exit(0);
	}
	close(fds[1]);

	status_t status = B_ERROR;
	if (read(fds[0], &status, sizeof(status)) != (ssize_t)sizeof(status))
		status = B_ERROR;
	close(fds[0]);
	while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
		;
	return status;
}


static status_t
job_info(const char* name, BMessage& info)
{
	BMessage message(B_GET_LAUNCH_JOB_INFO);
	message.AddInt32("user", getuid());
	message.AddString("name", name);
	return send(message, &info);
}


static bool
job_enabled(const char* name)
{
	BMessage info;
	return job_info(name, info) == B_OK && info.GetBool("enabled");
}


static team_id
job_team(const char* name)
{
	BMessage info;
	if (job_info(name, info) != B_OK || !info.GetBool("running"))
		return -1;
	return info.GetInt32("team", -1);
}


static BMessage
job_request(uint32 what, const char* name, uid_t forUser)
{
	BMessage message(what);
	message.AddInt32("user", forUser);
	message.AddString("name", name);
	return message;
}


static int32
count_strings(uint32 what, const char* field)
{
	BMessage message(what);
	message.AddInt32("user", getuid());
	BMessage reply;
	if (send(message, &reply) != B_OK)
		return -1;
	BStringList list;
	reply.FindStrings(field, &list);
	return list.CountStrings();
}


static int32
count_teams(const char* argument)
{
	int32 count = 0;
	int32 cookie = 0;
	team_info info;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, argument) != NULL)
			count++;
	}
	return count;
}


static const char*
denied(status_t status)
{
	return status == B_PERMISSION_DENIED ? "refused" : strerror(status);
}


// #pragma mark - sessions


static void
test_register_session()
{
	printf("the launch_daemon of a session:\n");

	// the one of this session has registered at boot: its jobs are listed
	BMessage info;
	check(job_info(kSessionJob, info) == B_OK, "the launch_daemon of this "
		"session is registered: the system launch_daemon passes a request "
		"for %s on to it", kSessionJob);

	// ports that are not the child's: one of this program, and one of a
	// job that runs
	const port_id parentPort = create_port(1, "sender test parent");
	BMessage running;
	job_info(kRunningService, running);
	const port_id jobPort = running.GetInt32("default port", -1);
	check(parentPort >= 0 && jobPort >= 0, "ports to try: %" B_PRId32
		" of this program, %" B_PRId32 " of the job %s", parentPort, jobPort,
		kRunningService);

	const int kResults = 9;
	int fds[2];
	if (pipe(fds) != 0)
		return;
	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		status_t results[kResults];
		for (int i = 0; i < kResults; i++)
			results[i] = B_ERROR;

		if (setgid(sOtherUser) == 0 && setuid(sOtherUser) == 0) {
			BLooper* looper = new BLooper("test session daemon");
			looper->Run();
			BMessenger own(looper);

			// for another user
			BMessage other(B_REGISTER_SESSION_DAEMON);
			other.AddInt32("user", sThirdUser);
			other.AddMessenger("daemon", own);
			results[0] = send(other);

			// for root
			BMessage root(B_REGISTER_SESSION_DAEMON);
			root.AddInt32("user", 0);
			root.AddMessenger("daemon", own);
			results[1] = send(root);

			// the system launch_daemon as its own session's daemon
			BMessage daemon(B_REGISTER_SESSION_DAEMON);
			daemon.AddInt32("user", sOtherUser);
			daemon.AddMessenger("daemon", sDaemon);
			results[2] = send(daemon);

			// a third team's port
			BMessenger parent;
			BMessenger::Private parentPrivate(parent);
			parentPrivate.SetTo(getppid(), sDaemonPort, B_PREFERRED_TOKEN);
			BMessage third(B_REGISTER_SESSION_DAEMON);
			third.AddInt32("user", sOtherUser);
			third.AddMessenger("daemon", parent);
			results[3] = send(third);

			// A messenger that names the child's own team, as it must, with
			// a port that is not the child's: the system launch_daemon's,
			// one of the parent, one of a running job, and one that does
			// not exist.
			port_id gone = create_port(1, "sender test gone");
			delete_port(gone);
			const port_id ports[4] = { sDaemonPort, parentPort, jobPort,
				gone };
			for (int i = 0; i < 4; i++) {
				BMessenger foreign;
				BMessenger::Private(foreign).SetTo(getpid(), ports[i],
					B_PREFERRED_TOKEN);
				BMessage request(B_REGISTER_SESSION_DAEMON);
				request.AddInt32("user", sOtherUser);
				request.AddMessenger("daemon", foreign);
				results[5 + i] = send(request);
			}

			// itself, for its own user
			BMessage self(B_REGISTER_SESSION_DAEMON);
			self.AddInt32("user", sOtherUser);
			self.AddMessenger("daemon", own);
			results[4] = send(self);
		}
		write(fds[1], results, sizeof(results));
		_exit(0);
	}
	close(fds[1]);
	status_t results[kResults];
	for (int i = 0; i < kResults; i++)
		results[i] = B_ERROR;
	read(fds[0], results, sizeof(results));
	close(fds[0]);
	while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
		;

	check(results[0] == B_PERMISSION_DENIED, "user %d registers one for "
		"user %d: %s", (int)sOtherUser, (int)sThirdUser, denied(results[0]));
	check(results[1] == B_PERMISSION_DENIED, "user %d registers one for "
		"root: %s", (int)sOtherUser, denied(results[1]));
	check(results[2] == B_PERMISSION_DENIED, "user %d registers the system "
		"launch_daemon as the one of its session: %s", (int)sOtherUser,
		denied(results[2]));
	check(results[3] == B_PERMISSION_DENIED, "user %d registers another "
		"team as the one of its session: %s", (int)sOtherUser,
		denied(results[3]));
	static const char* const kForeign[4] = {
		"the port of the system launch_daemon", "a port of another program",
		"a port of a running job", "a port that does not exist"
	};
	for (int i = 0; i < 4; i++) {
		check(results[5 + i] == B_PERMISSION_DENIED, "user %d registers its "
			"own team with %s: %s", (int)sOtherUser, kForeign[i],
			denied(results[5 + i]));
	}
	check(results[4] == B_OK, "user %d registers itself for its own "
		"session: %s", (int)sOtherUser, strerror(results[4]));
	delete_port(parentPort);

	// A request for a job nobody knows is passed on to the session's
	// launch_daemon, and answered: by the one of this session for root, and
	// not at all (the daemon that has just registered is gone) for the
	// other user. Either way the system launch_daemon answers the next
	// question at once: it has not passed anything on to itself.
	BMessage unknown(B_GET_LAUNCH_DATA);
	unknown.AddInt32("user", sOtherUser);
	unknown.AddString("name", "x-vnd.test-sender-no-such-job");
	const status_t unknownStatus = send(unknown);
	const bigtime_t asked = system_time();
	BMessage answered;
	const status_t infoStatus = job_info(kRunningService, answered);
	check(unknownStatus == B_NAME_NOT_FOUND && infoStatus == B_OK
			&& system_time() - asked < 10000000,
		"launch data of a job nobody knows, for user %d: %s; the next "
		"question is answered (%s) after %.2f s", (int)sOtherUser,
		strerror(unknownStatus), strerror(infoStatus),
		(system_time() - asked) / 1000000.0);

	// root for somebody else
	BLooper* looper = new BLooper("test session daemon");
	looper->Run();
	BMessage message(B_REGISTER_SESSION_DAEMON);
	message.AddInt32("user", sThirdUser);
	message.AddMessenger("daemon", BMessenger(looper));
	status_t status = send(message);
	check(status == B_PERMISSION_DENIED, "root registers one for user %d: "
		"%s", (int)sThirdUser, denied(status));
	looper->Lock();
	looper->Quit();

	// the session of this user still is the one it was
	check(job_info(kSessionJob, info) == B_OK, "requests for %s still reach "
		"the launch_daemon of this session", kSessionJob);
}


static void
test_launch_session()
{
	printf("starting a session:\n");

	const int32 daemons = count_teams("servers/launch_daemon");
	check(daemons == 2, "autologin (root) has started the session: %"
		B_PRId32 " launch_daemons run", daemons);

	// says it is for root, sent by somebody else
	BMessage message(B_LAUNCH_SESSION);
	message.AddInt32("user", 0);
	message.AddString("login", "user");
	status_t status = send_as(sOtherUser, message);
	snooze(1000000);
	const int32 after = count_teams("servers/launch_daemon");
	check(status == B_PERMISSION_DENIED && after == daemons, "user %d "
		"starts a session: %s, %" B_PRId32 " launch_daemons run",
		(int)sOtherUser, denied(status), after);
}


// #pragma mark - what the registrar reports


static void
test_registrar_reports()
{
	printf("what the registrar reports:\n");

	const team_id team = job_team(kRunningService);
	if (team < 0) {
		check(false, "%s does not run", kRunningService);
		return;
	}

	// the end of a team that has not ended, reported by root, and by
	// another user
	for (int i = 0; i < 2; i++) {
		BMessage ended(B_SYSTEM_OBJECT_UPDATE);
		ended.AddInt32("opcode", B_TEAM_DELETED);
		ended.AddInt32("team", team);
		if (i == 0)
			sDaemon.SendMessage(&ended);
		else
			send_as(sOtherUser, ended);
	}
	snooze(3000000);
	const int32 instances = count_teams("servers/power_daemon");
	check(job_team(kRunningService) == team && instances == 1,
		"the end of team %" B_PRId32 " (%s), reported by this program: the "
		"job has team %" B_PRId32 ", %" B_PRId32 " power_daemon runs",
		team, kRunningService, job_team(kRunningService), instances);

	// an application that was launched, reported by root
	BMessage before;
	job_info(kIdleService, before);
	const port_id ownPort = create_port(1, "sender test");
	BMessage launched(B_SOME_APP_LAUNCHED);
	launched.AddInt32("be:team", getpid());
	launched.AddString("be:signature", "application/x-vnd.haiku-midi_server");
	launched.AddInt32("be:port", ownPort);
	sDaemon.SendMessage(&launched);
	snooze(2000000);
	BMessage after;
	job_info(kIdleService, after);
	check(after.GetInt32("default port", -2)
			== before.GetInt32("default port", -3)
		&& after.GetInt32("team", -2) == before.GetInt32("team", -3),
		"an application launched as %s, reported by this program: the port "
		"of the job is %" B_PRId32 " (%" B_PRId32 " before)", kIdleService,
		after.GetInt32("default port", -2),
		before.GetInt32("default port", -3));
	delete_port(ownPort);

	// the registrar's own report: the service really ends, and is
	// launched again
	kill(team, SIGKILL);
	team_id restarted = -1;
	for (int32 tries = 0; tries < 300; tries++) {
		snooze(100000);
		restarted = job_team(kRunningService);
		if (restarted >= 0 && restarted != team)
			break;
		restarted = -1;
	}
	check(restarted >= 0, "the end of team %" B_PRId32 ", reported by the "
		"registrar: %s was launched again as team %" B_PRId32, team,
		kRunningService, restarted);
}


// #pragma mark - jobs and targets


static void
test_jobs()
{
	printf("jobs:\n");

	// a job of the system: root may, another user may not
	BMessage disable = job_request(B_ENABLE_LAUNCH_JOB, kIdleService, 0);
	disable.AddBool("enable", false);
	BMessage enable = job_request(B_ENABLE_LAUNCH_JOB, kIdleService, 0);
	enable.AddBool("enable", true);
	BMessage stop = job_request(B_STOP_LAUNCH_JOB, kRunningService, 0);
	stop.AddBool("force", true);
	BMessage start = job_request(B_LAUNCH_JOB, kIdleService, 0);

	const team_id team = job_team(kRunningService);

	status_t status = send_as(sOtherUser, disable);
	check(status == B_PERMISSION_DENIED && job_enabled(kIdleService),
		"user %d disables %s: %s, the job is %s", (int)sOtherUser,
		kIdleService, denied(status),
		job_enabled(kIdleService) ? "enabled" : "DISABLED");

	status = send_as(sOtherUser, stop);
	snooze(1000000);
	check(status == B_PERMISSION_DENIED && job_team(kRunningService) == team
			&& job_enabled(kRunningService),
		"user %d stops %s: %s, its team is %" B_PRId32 " (%" B_PRId32
		" before)", (int)sOtherUser, kRunningService, denied(status),
		job_team(kRunningService), team);

	status = send_as(0, disable);
	const bool disabled = !job_enabled(kIdleService);
	check(status == B_OK && disabled, "root disables %s: %s, the job is %s",
		kIdleService, strerror(status), disabled ? "disabled" : "enabled");

	// a disabled job is not started for somebody else, nor enabled
	status = send_as(sOtherUser, start);
	snooze(500000);
	check(status == B_PERMISSION_DENIED && !job_enabled(kIdleService)
			&& job_team(kIdleService) < 0,
		"user %d starts the disabled %s: %s", (int)sOtherUser, kIdleService,
		denied(status));
	status = send_as(sOtherUser, enable);
	check(status == B_PERMISSION_DENIED && !job_enabled(kIdleService),
		"user %d enables it: %s", (int)sOtherUser, denied(status));

	status = send_as(0, enable);
	check(status == B_OK && job_enabled(kIdleService), "root enables it "
		"again: %s", strerror(status));

	// a job that is no service is not started for somebody else
	BMessage oneShot = job_request(B_LAUNCH_JOB, kOneShotJob, 0);
	BMessage info;
	if (job_info(kOneShotJob, info) == B_OK) {
		status = send_as(sOtherUser, oneShot);
		check(status == B_PERMISSION_DENIED, "user %d starts the job %s: "
			"%s", (int)sOtherUser, kOneShotJob, denied(status));
	} else
		printf("  (no job %s here)\n", kOneShotJob);

	// an enabled service: anybody may ask for it to run, as
	// launch_media_server() does
	BMessage running = job_request(B_LAUNCH_JOB, kRunningService, 0);
	status = send_as(sOtherUser, running);
	check(status == B_OK && job_team(kRunningService) == team,
		"user %d asks for the enabled service %s, which runs: %s, its team "
		"is %" B_PRId32 " (%" B_PRId32 " before)", (int)sOtherUser,
		kRunningService, strerror(status), job_team(kRunningService), team);
	status = send_as(0, running);
	check(status == B_OK, "root asks for it: %s", strerror(status));

	// a job of this session (of root, here): passed on for root, not for
	// another user who says it is for root
	BMessage sessionDisable = job_request(B_ENABLE_LAUNCH_JOB, kSessionJob,
		0);
	sessionDisable.AddBool("enable", false);
	BMessage sessionEnable = job_request(B_ENABLE_LAUNCH_JOB, kSessionJob,
		0);
	sessionEnable.AddBool("enable", true);
	BMessage sessionStop = job_request(B_STOP_LAUNCH_JOB, kSessionJob, 0);
	const team_id sessionTeam = job_team(kSessionJob);

	status = send_as(sOtherUser, sessionDisable);
	status_t stopStatus = send_as(sOtherUser, sessionStop);
	snooze(1000000);
	check(status == B_PERMISSION_DENIED
			&& stopStatus == B_PERMISSION_DENIED
			&& job_enabled(kSessionJob)
			&& job_team(kSessionJob) == sessionTeam,
		"user %d disables and stops %s of this session: %s, %s; it is %s, "
		"team %" B_PRId32 " (%" B_PRId32 " before)", (int)sOtherUser,
		kSessionJob, denied(status), denied(stopStatus),
		job_enabled(kSessionJob) ? "enabled" : "DISABLED",
		job_team(kSessionJob), sessionTeam);

	status = send_as(0, sessionDisable);
	const bool sessionDisabled = !job_enabled(kSessionJob);
	status_t enableStatus = send_as(0, sessionEnable);
	check(status == B_OK && sessionDisabled && enableStatus == B_OK
			&& job_enabled(kSessionJob),
		"root disables it (%s, %s) and enables it again (%s)",
		strerror(status), sessionDisabled ? "disabled" : "still enabled",
		strerror(enableStatus));
}


static void
test_targets()
{
	printf("targets:\n");

	const int32 targets = count_strings(B_GET_LAUNCH_TARGETS, "target");
	const int32 jobs = count_strings(B_GET_LAUNCH_JOBS, "job");

	// a target of the system launch_daemon
	BMessage launch(B_LAUNCH_TARGET);
	launch.AddInt32("user", 0);
	launch.AddString("target", "init");
	status_t status = send_as(sOtherUser, launch);
	check(status == B_PERMISSION_DENIED, "user %d launches the target "
		"init: %s", (int)sOtherUser, denied(status));

	BMessage copy(B_LAUNCH_TARGET);
	copy.AddInt32("user", 0);
	copy.AddString("target", "sender_test_copy");
	copy.AddString("base target", "init");
	status = send_as(sOtherUser, copy);
	check(status == B_PERMISSION_DENIED
			&& count_strings(B_GET_LAUNCH_TARGETS, "target") == targets
			&& count_strings(B_GET_LAUNCH_JOBS, "job") == jobs,
		"user %d makes a target from the target init: %s, %" B_PRId32
		" targets and %" B_PRId32 " jobs (%" B_PRId32 " and %" B_PRId32
		" before)", (int)sOtherUser, denied(status),
		count_strings(B_GET_LAUNCH_TARGETS, "target"),
		count_strings(B_GET_LAUNCH_JOBS, "job"), targets, jobs);

	BMessage stop(B_STOP_LAUNCH_TARGET);
	stop.AddInt32("user", 0);
	stop.AddString("target", "init");
	status = send_as(sOtherUser, stop);
	check(status == B_PERMISSION_DENIED, "user %d stops the target init: "
		"%s", (int)sOtherUser, denied(status));

	// the desktop target of this session, which is launched already
	const team_id tracker = job_team("x-vnd.be-trak");
	BMessage desktop(B_LAUNCH_TARGET);
	desktop.AddInt32("user", 0);
	desktop.AddString("target", "desktop");
	BMessage desktopStop(B_STOP_LAUNCH_TARGET);
	desktopStop.AddInt32("user", 0);
	desktopStop.AddString("target", "desktop");

	status = send_as(sOtherUser, desktop);
	status_t stopStatus = send_as(sOtherUser, desktopStop);
	snooze(1000000);
	check(status == B_PERMISSION_DENIED
			&& stopStatus == B_PERMISSION_DENIED
			&& job_team("x-vnd.be-trak") == tracker,
		"user %d launches and stops the desktop target of this session: "
		"%s, %s; Tracker is team %" B_PRId32 " (%" B_PRId32 " before)",
		(int)sOtherUser, denied(status), denied(stopStatus),
		job_team("x-vnd.be-trak"), tracker);

	// (the first boot prompt asks for it like this)
	status = send_as(0, desktop);
	check(status == B_OK, "root launches the desktop target, which is "
		"launched already: %s", strerror(status));
}


// #pragma mark - events


static BMessage
event_request(uint32 what, const char* owner, const char* name)
{
	BMessage message(what);
	message.AddInt32("user", 0);
	message.AddMessenger("source", BMessenger());
	message.AddString("owner", owner);
	message.AddString("name", name);
	return message;
}


static void
test_events()
{
	printf("events:\n");

	// the app_server and the mount_server have registered and notified
	// theirs: the desktop target waits for them
	check(job_team("x-vnd.be-trak") >= 0, "the events of the app_server "
		"and the mount_server were accepted: the desktop runs");

	static const uint32 kRequests[] = {
		B_REGISTER_LAUNCH_EVENT, B_NOTIFY_LAUNCH_EVENT,
		B_RESET_STICKY_LAUNCH_EVENT, B_UNREGISTER_LAUNCH_EVENT
	};
	static const char* const kNames[] = {
		"registers", "notifies", "resets", "removes"
	};

	// another user, an event of its own and those of the system
	for (int i = 0; i < 4; i++) {
		BMessage own = event_request(kRequests[i],
			"application/x-vnd.test-sender", "sender_test_event");
		status_t status = send_as(sOtherUser, own);
		BMessage desktop = event_request(kRequests[i],
			"application/x-vnd.Haiku-app_server", "desktop_available");
		status_t desktopStatus = send_as(sOtherUser, desktop);
		check(status == B_PERMISSION_DENIED
				&& desktopStatus == B_PERMISSION_DENIED,
			"user %d %s an event of its own and desktop_available: %s, %s",
			(int)sOtherUser, kNames[i], denied(status),
			denied(desktopStatus));
	}

	// root, the event of a job that runs
	if (job_team(kEventOwnerJob) >= 0) {
		for (int i = 0; i < 4; i++) {
			BMessage mount = event_request(kRequests[i],
				"application/x-vnd.Haiku-mount_server",
				"initial_volumes_mounted");
			status_t status = send_as(0, mount);
			check(status == B_PERMISSION_DENIED, "root %s the event "
				"initial_volumes_mounted of the mount_server, which runs: "
				"%s", kNames[i], denied(status));
		}
	} else
		check(false, "%s does not run", kEventOwnerJob);

	// root, the same event by its name, with an owner that is no job: the
	// event is found by its name, and is still the mount_server's
	if (job_team(kEventOwnerJob) >= 0) {
		for (int i = 1; i < 4; i++) {
			BMessage mount = event_request(kRequests[i],
				"application/x-vnd.test-sender", "initial_volumes_mounted");
			status_t status = send_as(0, mount);
			check(status == B_PERMISSION_DENIED, "root %s the event "
				"initial_volumes_mounted, naming another owner: %s",
				kNames[i], denied(status));
		}
	}

	// root, an event of its own (nothing replies to a notification that is
	// accepted)
	for (int i = 0; i < 4; i++) {
		BMessage own = event_request(kRequests[i],
			"application/x-vnd.test-sender", "sender_test_event");
		status_t status = send_as(0, own);
		const bool replies = kRequests[i] == B_REGISTER_LAUNCH_EVENT
			|| kRequests[i] == B_UNREGISTER_LAUNCH_EVENT;
		check(replies ? status == B_OK : status != B_PERMISSION_DENIED,
			"root %s an event of its own: %s", kNames[i],
			status == (status_t)B_NO_REPLY ? "accepted" : strerror(status));
	}

	snooze(1000000);
	check(job_team("x-vnd.be-trak") >= 0 && job_team("x-vnd.be-tskb") >= 0,
		"Tracker and Deskbar run afterwards");
}


// #pragma mark -


int
main()
{
	if (geteuid() != 0) {
		printf("FAIL: to be run as root\n");
		return 1;
	}

	sDaemonPort = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	port_info portInfo;
	if (sDaemonPort < 0 || get_port_info(sDaemonPort, &portInfo) != B_OK) {
		printf("FAIL: no launch_daemon\n");
		return 1;
	}
	sDaemonTeam = portInfo.team;
	BMessenger::Private daemonPrivate(sDaemon);
	daemonPrivate.SetTo(sDaemonTeam, sDaemonPort, B_PREFERRED_TOKEN);

	// users nobody else has, and no run of this test before
	sOtherUser = 30000 + getpid() % 10000;
	sThirdUser = sOtherUser + 10000;

	BMessage info;
	if (job_info(kIdleService, info) != B_OK || info.GetBool("running")
		|| !info.GetBool("enabled")) {
		printf("FAIL: %s is expected to be enabled and not to run\n",
			kIdleService);
		return 1;
	}

	test_register_session();
	test_launch_session();
	test_registrar_reports();
	test_jobs();
	test_targets();
	test_events();

	port_info after;
	check(get_port_info(sDaemonPort, &after) == B_OK
			&& after.team == sDaemonTeam
			&& find_port(B_LAUNCH_DAEMON_PORT_NAME) == sDaemonPort,
		"the launch_daemon is the same team afterwards");

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

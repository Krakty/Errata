/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The registrar writes messages for others: what a BMessageRunner was
	given, to the target it was given, and what BRoster::Broadcast() was
	given, to every application of the roster. For the kernel, and so for
	whoever asks who has sent a message, these are messages of the
	registrar, which is root, and whose reports the launch_daemon acts on.

	Two things keep that from meaning anything to a launch_daemon, and the
	test checks both:

	registrar	It does not take a message runner whose target is a port of
			a launch_daemon (BMessageRunner::InitCheck() is
			B_NOT_ALLOWED), and leaves the ports of launch_daemons out
			of a broadcast: the test puts an entry into the roster whose
			port is the one of its own launch_daemon, and no launch_daemon
			may answer the broadcast. A runner for a looper of the test
			itself, and a broadcast to an application of the test, work
			as ever.
	daemon		A launch_daemon does not grant the registrar's team what it
			grants root: start, stop, enable, targets, events, sessions.
			The test runs a launch_daemon of its own (test_launch_daemon,
			which reads /boot/home/test_launch) that is told to take the
			test for the registrar, makes each kind of request, and
			expects B_PERMISSION_DENIED and nothing changed. The same
			requests from a child (root, another team) are granted, and
			the questions anybody may ask are answered to the test.
			A request that names the session of another user is refused,
			also from root.

	Nothing here is acted on if it is not refused: the runner messages
	have a code nobody knows, the broadcast is a question for the list of
	targets, and the requests are for jobs of the test's own launch_daemon.

	Run it as root in the desktop session of a test system.

	Usage: launch_daemon_registrar_test <test_launch_daemon>
*/


#include <Application.h>
#include <List.h>
#include <Looper.h>
#include <Message.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Entry.h>

#include <LaunchDaemonDefs.h>
#include <MessagePrivate.h>
#include <MessengerPrivate.h>
#include <RosterPrivate.h>
#include <TokenSpace.h>


using namespace BPrivate;


static const char* const kLaunchDirectory = "/boot/home/test_launch";
static const char* const kLaunchFile = "/boot/home/test_launch/registrar_test";
static const char* const kAppSignature = "application/x-vnd.test-lhrt-app";
static const char* const kEntrySignature
	= "application/x-vnd.test-lhrt-entry";
static const char* const kService = "x-vnd.test-lhrt-service";
static const char* const kJob = "x-vnd.test-lhrt-job";
static const char* const kTarget = "lhrt_target";

static const uint32 kMsgTick = 'lhrT';
static const uint32 kMsgNothing = 'lhrN';
static const uint32 kMsgAppAnswer = 'lhrA';

static const int32 kMaxDaemons = 8;

static int sFailures = 0;
static team_id sDaemonTeams[kMaxDaemons];
static int32 sDaemonTeamCount = 0;
static BMessenger sTestDaemon;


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


static bool
is_daemon_team(team_id team)
{
	for (int32 i = 0; i < sDaemonTeamCount; i++) {
		if (sDaemonTeams[i] == team)
			return true;
	}
	return false;
}


/*!	Counts what arrives: the messages of the test's own runner, the answers
	of the test's application, and whatever a launch_daemon has written.
*/
class Receiver : public BLooper {
public:
	Receiver()
		:
		BLooper("registrar test receiver"),
		fTicks(0),
		fAppAnswers(0),
		fFromDaemons(0),
		fOthers(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		team_id team = -1;
		uid_t user = (uid_t)-1;
		BMessage::Private(message).GetPortSender(team, user);

		if (is_daemon_team(team)) {
			printf("  (from the launch_daemon team %" B_PRId32 ": %#" B_PRIx32
				")\n", team, message->what);
			atomic_add(&fFromDaemons, 1);
		} else if (message->what == kMsgTick)
			atomic_add(&fTicks, 1);
		else if (message->what == kMsgAppAnswer)
			atomic_add(&fAppAnswers, 1);
		else
			atomic_add(&fOthers, 1);
	}

	int32	fTicks;
	int32	fAppAnswers;
	int32	fFromDaemons;
	int32	fOthers;
};


/*!	The application that is to get the broadcast: it answers the question
	the launch_daemons are not asked.
*/
class TestApp : public BApplication {
public:
	TestApp()
		:
		BApplication(kAppSignature)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == B_GET_LAUNCH_TARGETS) {
			BMessage answer(kMsgAppAnswer);
			message->SendReply(&answer);
			return;
		}
		BApplication::MessageReceived(message);
	}
};


static int
app_main()
{
	TestApp app;
	app.Run();
	return 0;
}


/*!	Puts this team into the roster as an application whose port is \a port,
	which is not its own: the registrar takes the port of an application
	from the registration. Stays until it is killed.
*/
static int
entry_main(const char* self, port_id port)
{
	entry_ref ref;
	status_t status = get_ref_for_path(self, &ref);
	uint32 token = 0;
	team_id otherTeam = -1;
	if (status == B_OK) {
		status = BRoster::Private().AddApplication(kEntrySignature, &ref,
			B_MULTIPLE_LAUNCH, getpid(), find_thread(NULL), port, true,
			&token, &otherTeam);
	}
	if (status != B_OK) {
		printf("  (registering an application with port %" B_PRId32 ": %s)\n",
			port, strerror(status));
		fflush(stdout);
		return 1;
	}

	snooze(120000000);
	return 0;
}


static status_t
send(const BMessenger& daemon, BMessage& message, BMessage* _reply = NULL)
{
	BMessage reply;
	status_t status = daemon.SendMessage(&message, &reply, 5000000LL,
		20000000LL);
	if (status == B_OK)
		status = reply.what;
	if (_reply != NULL)
		*_reply = reply;
	return status;
}


/*!	Sends \a message from a child: root as well, but another team.
*/
static status_t
send_from_child(const BMessenger& daemon, BMessage& message)
{
	int fds[2];
	if (pipe(fds) != 0)
		return errno;

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		close(fds[0]);
		status_t status = send(daemon, message);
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


static const char*
denied(status_t status)
{
	return status == B_PERMISSION_DENIED ? "refused" : strerror(status);
}


static port_id
find_team_port(team_id team, const char* name, port_id notThis = -1)
{
	int32 cookie = 0;
	port_info info;
	while (get_next_port_info(team, &cookie, &info) == B_OK) {
		if (info.port != notThis
			&& (name == NULL || strcmp(info.name, name) == 0)) {
			return info.port;
		}
	}
	return -1;
}


// #pragma mark - the registrar


static void
test_runner_refused(Receiver* receiver, const char* what, team_id namedTeam,
	port_id port)
{
	BMessenger target;
	BMessenger::Private(target).SetTo(namedTeam, port, B_PREFERRED_TOKEN);

	BMessage message(kMsgNothing);
	BMessenger replyTo(receiver);
	BMessageRunner runner(target, &message, 200000, 1, replyTo);
	const status_t status = runner.InitCheck();
	check(status == B_NOT_ALLOWED, "a message runner for %s (port %" B_PRId32
		", named team %" B_PRId32 "): %s", what, port, namedTeam,
		status == B_NOT_ALLOWED ? "refused" : strerror(status));
}


static void
test_registrar(Receiver* receiver, team_id systemDaemon, port_id systemPort,
	team_id testDaemon, port_id testPort, const char* self)
{
	printf("the registrar:\n");

	// a runner for ourselves, as every application has them
	{
		BMessage tick(kMsgTick);
		BMessenger own(receiver);
		BMessageRunner runner(own, &tick, 100000, 3);
		check(runner.InitCheck() == B_OK, "a message runner for a looper of "
			"this program: %s", strerror(runner.InitCheck()));
		snooze(2000000);
		check(atomic_get(&receiver->fTicks) == 3, "its message arrived %"
			B_PRId32 " times of 3", atomic_get(&receiver->fTicks));
	}

	// runners for the launch_daemons
	test_runner_refused(receiver, "the system launch_daemon", systemDaemon,
		systemPort);
	test_runner_refused(receiver, "the system launch_daemon's port, the "
		"messenger naming this team", getpid(), systemPort);

	const port_id otherPort = find_team_port(systemDaemon, NULL, systemPort);
	if (otherPort >= 0) {
		test_runner_refused(receiver, "another port the system launch_daemon "
			"owns", systemDaemon, otherPort);
	} else
		printf("  (the system launch_daemon owns no other port)\n");

	int32 sessionDaemons = 0;
	for (int32 i = 0; i < sDaemonTeamCount; i++) {
		const team_id team = sDaemonTeams[i];
		if (team == systemDaemon || team == testDaemon)
			continue;
		const port_id port = find_team_port(team,
			B_SESSION_LAUNCH_DAEMON_PORT_NAME);
		if (port < 0)
			continue;
		test_runner_refused(receiver, "the launch_daemon of the session",
			team, port);
		sessionDaemons++;
	}
	check(sessionDaemons > 0, "%" B_PRId32 " launch_daemon of a session "
		"found to try", sessionDaemons);

	test_runner_refused(receiver, "the launch_daemon of this test",
		testDaemon, testPort);

	snooze(1000000);
	check(atomic_get(&receiver->fFromDaemons) == 0, "no launch_daemon has "
		"answered a runner's message (%" B_PRId32 ")",
		atomic_get(&receiver->fFromDaemons));

	// a broadcast: to the application of the test, not to a launch_daemon
	fflush(stdout);
	pid_t app = fork();
	if (app == 0) {
		execl(self, self, "--app", (char*)NULL);
		_exit(1);
	}
	team_id appTeam = -1;
	for (int32 tries = 0; tries < 100 && appTeam < 0; tries++) {
		snooze(100000);
		appTeam = be_roster->TeamFor(kAppSignature);
	}
	check(appTeam >= 0, "the application of the test is in the roster");

	// The launch_daemons are not in the roster themselves. An entry
	// whose port is the one of the test's launch_daemon: a broadcast
	// goes to the ports of the entries.
	char portString[16];
	snprintf(portString, sizeof(portString), "%d", (int)testPort);
	fflush(stdout);
	pid_t entry = fork();
	if (entry == 0) {
		execl(self, self, "--entry", portString, (char*)NULL);
		_exit(1);
	}
	app_info entryInfo;
	entryInfo.port = -1;
	for (int32 tries = 0; tries < 100; tries++) {
		snooze(100000);
		if (be_roster->GetRunningAppInfo(entry, &entryInfo) == B_OK)
			break;
		entryInfo.port = -1;
	}
	check(entryInfo.port == testPort, "the roster has an entry (team %d) "
		"whose port is %" B_PRId32 ", the one of the test's launch_daemon "
		"(%" B_PRId32 ")", (int)entry, entryInfo.port, testPort);

	// The registrar goes by the port: the looper port of an application
	// has to be the application's, also of one a launch_daemon has
	// launched and made the port for, or its message runners would be
	// refused.
	BList all;
	be_roster->GetAppList(&all);
	int32 applications = 0;
	int32 ownPort = 0;
	int32 daemonsPort = 0;
	for (int32 i = 0; i < all.CountItems(); i++) {
		const team_id team = (team_id)(addr_t)all.ItemAt(i);
		port_info info;
		app_info appInfo;
		if (is_daemon_team(team) || team == entry
			|| be_roster->GetRunningAppInfo(team, &appInfo) != B_OK
			|| get_port_info(appInfo.port, &info) != B_OK) {
			continue;
		}
		applications++;
		if (info.team == team)
			ownPort++;
		else if (is_daemon_team(info.team)) {
			printf("  (the port of %s is owned by the launch_daemon team %"
				B_PRId32 ")\n", appInfo.signature, info.team);
			daemonsPort++;
		} else {
			printf("  (the port of %s, team %" B_PRId32 ", is owned by team %"
				B_PRId32 ")\n", appInfo.signature, team, info.team);
		}
	}
	check(applications > 3 && daemonsPort == 0, "%" B_PRId32 " other "
		"applications in the roster: %" B_PRId32 " own their looper port, "
		"a launch_daemon owns that of %" B_PRId32, applications, ownPort,
		daemonsPort);

	const int32 fromDaemons = atomic_get(&receiver->fFromDaemons);
	BMessage question(B_GET_LAUNCH_TARGETS);
	question.AddInt32("user", getuid());
	status_t status = be_roster->Broadcast(&question, BMessenger(receiver));
	snooze(4000000);
	check(status == B_OK && atomic_get(&receiver->fAppAnswers) == 1,
		"a broadcast: %s, the application of the test has answered %" B_PRId32
		" time", strerror(status), atomic_get(&receiver->fAppAnswers));
	check(atomic_get(&receiver->fFromDaemons) == fromDaemons, "no "
		"launch_daemon has answered the broadcast (%" B_PRId32 " answers of "
		"launch_daemons, %" B_PRId32 " of others)",
		atomic_get(&receiver->fFromDaemons) - fromDaemons,
		atomic_get(&receiver->fOthers));

	kill(app, SIGKILL);
	waitpid(app, NULL, 0);
	kill(entry, SIGKILL);
	waitpid(entry, NULL, 0);
}


// #pragma mark - the launch_daemon


static status_t
job_info(const char* name, BMessage& info)
{
	BMessage message(B_GET_LAUNCH_JOB_INFO);
	message.AddInt32("user", getuid());
	message.AddString("name", name);
	return send(sTestDaemon, message, &info);
}


static bool
job_enabled(const char* name)
{
	BMessage info;
	return job_info(name, info) == B_OK && info.GetBool("enabled");
}


static BMessage
job_request(uint32 what, const char* name)
{
	BMessage message(what);
	message.AddInt32("user", getuid());
	message.AddString("name", name);
	return message;
}


static BMessage
event_request(uint32 what)
{
	BMessage message(what);
	message.AddInt32("user", getuid());
	message.AddMessenger("source", BMessenger());
	message.AddString("owner", "application/x-vnd.test-lhrt");
	message.AddString("name", "lhrt_event");
	return message;
}


static void
test_daemon(Receiver* receiver)
{
	printf("the launch_daemon (of the test, which takes this program for "
		"the registrar):\n");

	BMessage info;
	status_t status = job_info(kService, info);
	check(status == B_OK && info.GetBool("enabled"), "a question is answered "
		"to the registrar's team: %s is %s (%s)", kService,
		info.GetBool("enabled") ? "enabled" : "not enabled", strerror(status));

	BMessage data(B_GET_LAUNCH_DATA);
	data.AddInt32("user", getuid());
	data.AddString("name", "x-vnd.test-lhrt-no-such-job");
	status = send(sTestDaemon, data);
	check(status == B_NAME_NOT_FOUND, "launch data, which the registrar asks "
		"for, for a job that does not exist: %s", strerror(status));

	// jobs
	BMessage disable = job_request(B_ENABLE_LAUNCH_JOB, kService);
	disable.AddBool("enable", false);
	BMessage enable = job_request(B_ENABLE_LAUNCH_JOB, kService);
	enable.AddBool("enable", true);

	status = send(sTestDaemon, disable);
	const bool refusesRegistrar = status == B_PERMISSION_DENIED
		&& job_enabled(kService);
	check(refusesRegistrar, "the registrar's team disables %s: %s, the job "
		"is %s", kService, denied(status),
		job_enabled(kService) ? "enabled" : "DISABLED");

	BMessage stop = job_request(B_STOP_LAUNCH_JOB, kService);
	status = send(sTestDaemon, stop);
	check(status == B_PERMISSION_DENIED && job_enabled(kService),
		"the registrar's team stops it: %s, the job is %s", denied(status),
		job_enabled(kService) ? "enabled" : "DISABLED");

	BMessage start = job_request(B_LAUNCH_JOB, kJob);
	status = send(sTestDaemon, start);
	BMessage jobInfo;
	job_info(kJob, jobInfo);
	check(status == B_PERMISSION_DENIED && !jobInfo.GetBool("launched"),
		"the registrar's team starts the job %s: %s, the job was %s",
		kJob, denied(status),
		jobInfo.GetBool("launched") ? "LAUNCHED" : "not launched");

	// targets
	BMessage target(B_LAUNCH_TARGET);
	target.AddInt32("user", getuid());
	target.AddString("target", kTarget);
	status = send(sTestDaemon, target);
	check(status == B_PERMISSION_DENIED, "the registrar's team launches the "
		"target %s: %s", kTarget, denied(status));

	BMessage targetStop(B_STOP_LAUNCH_TARGET);
	targetStop.AddInt32("user", getuid());
	targetStop.AddString("target", kTarget);
	status = send(sTestDaemon, targetStop);
	check(status == B_PERMISSION_DENIED, "the registrar's team stops the "
		"target: %s", denied(status));

	// events
	static const uint32 kRequests[] = {
		B_REGISTER_LAUNCH_EVENT, B_NOTIFY_LAUNCH_EVENT,
		B_RESET_STICKY_LAUNCH_EVENT, B_UNREGISTER_LAUNCH_EVENT
	};
	static const char* const kNames[] = {
		"registers", "notifies", "resets", "removes"
	};
	for (int i = 0; i < 4; i++) {
		BMessage event = event_request(kRequests[i]);
		status = send(sTestDaemon, event);
		check(status == B_PERMISSION_DENIED, "the registrar's team %s an "
			"event: %s", kNames[i], denied(status));
	}

	// sessions (only asked of a daemon that has refused the rest: it would
	// start a session otherwise)
	if (refusesRegistrar) {
		BMessage session(B_LAUNCH_SESSION);
		session.AddInt32("user", 0);
		session.AddString("login", "user");
		status = send(sTestDaemon, session);
		check(status == B_PERMISSION_DENIED, "the registrar's team starts a "
			"session: %s", denied(status));
	} else
		check(false, "starting a session was not tried");

	BMessage registerDaemon(B_REGISTER_SESSION_DAEMON);
	registerDaemon.AddInt32("user", getuid());
	registerDaemon.AddMessenger("daemon", BMessenger(receiver));
	status = send(sTestDaemon, registerDaemon);
	check(status == B_PERMISSION_DENIED, "the registrar's team registers "
		"itself as the launch_daemon of a session: %s", denied(status));

	// the same from root in another team
	status = send_from_child(sTestDaemon, disable);
	const bool disabled = !job_enabled(kService);
	status_t enableStatus = send_from_child(sTestDaemon, enable);
	check(status == B_OK && disabled && enableStatus == B_OK
			&& job_enabled(kService),
		"root in another team disables %s (%s, %s) and enables it again (%s)",
		kService, strerror(status), disabled ? "disabled" : "still enabled",
		strerror(enableStatus));

	// the same from root, for the session of another user: what the system
	// launch_daemon passes on for a user comes from root and names that user
	const int32 otherUser = getuid() + 1234;
	BMessage otherDisable = disable;
	otherDisable.ReplaceInt32("user", otherUser);
	status = send_from_child(sTestDaemon, otherDisable);
	check(status == B_PERMISSION_DENIED && job_enabled(kService),
		"root disables %s for the session of user %" B_PRId32 ", which this "
		"launch_daemon is not of: %s, the job is %s", kService, otherUser,
		denied(status), job_enabled(kService) ? "enabled" : "DISABLED");

	BMessage otherStart = start;
	otherStart.ReplaceInt32("user", otherUser);
	status = send_from_child(sTestDaemon, otherStart);
	jobInfo.MakeEmpty();
	job_info(kJob, jobInfo);
	check(status == B_PERMISSION_DENIED && !jobInfo.GetBool("launched"),
		"root starts %s for that session: %s, the job was %s", kJob,
		denied(status),
		jobInfo.GetBool("launched") ? "LAUNCHED" : "not launched");

	for (int i = 0; i < 4; i++) {
		BMessage event = event_request(kRequests[i]);
		status = send_from_child(sTestDaemon, event);
		const bool replies = kRequests[i] == B_REGISTER_LAUNCH_EVENT
			|| kRequests[i] == B_UNREGISTER_LAUNCH_EVENT;
		check(replies ? status == B_OK : status != B_PERMISSION_DENIED,
			"root in another team %s an event: %s", kNames[i],
			status == (status_t)B_NO_REPLY ? "accepted" : strerror(status));
	}
}


// #pragma mark -


static bool
write_launch_file()
{
	mkdir(kLaunchDirectory, 0755);

	FILE* file = fopen(kLaunchFile, "w");
	if (file == NULL)
		return false;

	fprintf(file, "service %s {\n\tlaunch /bin/true\n\ton_demand\n}\n\n",
		kService);
	fprintf(file, "job %s {\n\tlaunch /bin/true\n\ton_demand\n}\n\n", kJob);
	fprintf(file, "target %s {\n\tjob x-vnd.test-lhrt-target-job {\n"
		"\t\tlaunch /bin/true\n\t}\n}\n", kTarget);

	fclose(file);
	return true;
}


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "--app") == 0)
		return app_main();
	if (argc == 3 && strcmp(argv[1], "--entry") == 0) {
		char path[B_PATH_NAME_LENGTH];
		if (realpath(argv[0], path) == NULL)
			return 1;
		return entry_main(path, atoi(argv[2]));
	}
	if (argc != 2 || argv[1][0] == '-') {
		fprintf(stderr, "Usage: %s <test_launch_daemon>\n", argv[0]);
		return 1;
	}
	if (geteuid() != 0) {
		printf("FAIL: to be run as root\n");
		return 1;
	}

	char self[B_PATH_NAME_LENGTH];
	if (realpath(argv[0], self) == NULL) {
		printf("FAIL: can't find myself: %s\n", strerror(errno));
		return 1;
	}

	const port_id systemPort = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	port_info portInfo;
	if (systemPort < 0 || get_port_info(systemPort, &portInfo) != B_OK) {
		printf("FAIL: no launch_daemon\n");
		return 1;
	}
	const team_id systemDaemon = portInfo.team;

	if (!write_launch_file()) {
		printf("FAIL: can't write %s: %s\n", kLaunchFile, strerror(errno));
		return 1;
	}

	// the launch_daemon of the test, for which this team is the registrar
	char ownTeam[16];
	snprintf(ownTeam, sizeof(ownTeam), "%d", (int)getpid());
	fflush(stdout);
	pid_t daemon = fork();
	if (daemon == 0) {
		setenv("TEST_LAUNCH_DAEMON_REGISTRAR_TEAM", ownTeam, 1);
		execl(argv[1], argv[1], "user", (char*)NULL);
		_exit(1);
	}

	port_id testPort = -1;
	for (int32 tries = 0; tries < 300 && testPort < 0; tries++) {
		snooze(100000);
		testPort = find_team_port(daemon, B_SESSION_LAUNCH_DAEMON_PORT_NAME);
	}
	if (testPort < 0) {
		printf("FAIL: %s does not run, or has no port\n", argv[1]);
		kill(daemon, SIGKILL);
		return 1;
	}
	BMessenger::Private(sTestDaemon).SetTo(daemon, testPort,
		B_PREFERRED_TOKEN);
	snooze(3000000);
		// (it reads its files and registers)

	// every team that runs a launch_daemon
	int32 cookie = 0;
	team_info teamInfo;
	while (get_next_team_info(&cookie, &teamInfo) == B_OK
		&& sDaemonTeamCount < kMaxDaemons) {
		if (teamInfo.team == systemDaemon || teamInfo.team == daemon
			|| strstr(teamInfo.args, "servers/launch_daemon") != NULL) {
			sDaemonTeams[sDaemonTeamCount++] = teamInfo.team;
		}
	}
	printf("launch_daemons: system team %" B_PRId32 " port %" B_PRId32
		", of the test team %d port %" B_PRId32 ", %" B_PRId32 " in all\n",
		systemDaemon, systemPort, (int)daemon, testPort, sDaemonTeamCount);

	Receiver* receiver = new Receiver;
	receiver->Run();

	test_registrar(receiver, systemDaemon, systemPort, daemon, testPort,
		self);
	test_daemon(receiver);

	team_info after;
	check(get_team_info(daemon, &after) == B_OK, "the launch_daemon of the "
		"test still runs");
	check(get_port_info(systemPort, &portInfo) == B_OK
			&& portInfo.team == systemDaemon,
		"the system launch_daemon is the same team afterwards");

	kill(daemon, SIGKILL);
	waitpid(daemon, NULL, 0);
	unlink(kLaunchFile);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

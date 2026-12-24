/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The launch_daemon tells itself things: the port a service has got
	('ldup'), a restart that is due ('ldrj'), the answer of a session's
	launch_daemon ('ldsr'), an event that was triggered ('ldet'). It keeps
	them in a queue of its own; a message with one of these codes that
	arrives in its looper, by whatever way, is not its own and is ignored.

	This program is not the launch_daemon. It sends these messages to a
	launch_daemon by every way a message of somebody else can get there,
	and checks each time that nothing has changed and that the daemon is
	still the same team and answers:

	1. written to its port;
	2. written to its port as a reply;
	3. with the daemon itself as the address to reply to (by team, by port
	   only, and with every handler token from 0 to 31), and a request that
	   root may make (disable a job) sent the same way: the daemon must not
	   act on it, while it does when the reply comes back here;
	4. while a request waits for the user launch_daemon, as that one's
	   answer (the user launch_daemon is stopped meanwhile);
	5. as the answer of a session's launch_daemon: a child with a user ID of
	   its own registers as the launch_daemon of that user's session, asks
	   for the lists and the log, and answers what the system launch_daemon
	   passes on to it with each of the codes and with fields that are not
	   asked for. The reply the client gets must have an error code or
	   B_OK, never the code of the answer, and only the fields of a list.

	Parts 4 and 5 need the system launch_daemon and a desktop session; part
	4 stops the user launch_daemon for two seconds. Run it in a test system.

	Usage: launch_daemon_internal_message_test [ --port <port> ]
		--port	a launch_daemon in user mode to test (test_launch_daemon,
				which can be run with a debug heap) instead of the system
				launch_daemon; parts 1 to 3 only.
*/


#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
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
#include <MessagePrivate.h>
#include <MessengerPrivate.h>
#include <TokenSpace.h>


using namespace BPrivate;


// the internal messages of the launch_daemon, see LaunchDaemon.h
static const uint32 kMsgEventTriggered = 'ldet';
static const uint32 kMsgRestartJob = 'ldrj';
static const uint32 kMsgUpdateDefaultPort = 'ldup';
static const uint32 kMsgSessionReply = 'ldsr';
static const uint32 kMsgInternalWake = 'ldwk';

static const uint32 kInternalKinds[] = {
	kMsgUpdateDefaultPort, kMsgRestartJob, kMsgSessionReply,
	kMsgEventTriggered, kMsgInternalWake
};
static const int32 kInternalKindCount = 5;

static const char* kMarker = "x-vnd.test-not-a-job-of-the-session";
static const int32 kMaxServices = 8;
static const int32 kMaxIdleJobs = 32;

static int sFailures = 0;

static BMessenger sDaemon;
static team_id sDaemonTeam = -1;
static port_id sDaemonPort = -1;
static bool sSystemDaemon = true;

static BString sServices[kMaxServices];
static team_id sTeams[kMaxServices];
static port_id sPorts[kMaxServices];
static int32 sServiceCount = 0;
static BString sIdleJobs[kMaxIdleJobs];
static int32 sIdleCount = 0;
static int32 sJobCount = 0;
static port_id sOwnPort = -1;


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


static status_t
request(BMessage& message, BMessage& reply)
{
	if (!message.HasInt32("user"))
		message.AddInt32("user", getuid());
	status_t status = sDaemon.SendMessage(&message, &reply, 5000000LL,
		30000000LL);
	if (status == B_OK)
		status = reply.what;
	return status;
}


static status_t
get_jobs(BStringList& jobs)
{
	BMessage message(B_GET_LAUNCH_JOBS);
	BMessage reply;
	status_t status = request(message, reply);
	if (status == B_OK)
		status = reply.FindStrings("job", &jobs);
	return status;
}


static status_t
get_job_info(const char* name, BMessage& info)
{
	BMessage message(B_GET_LAUNCH_JOB_INFO);
	message.AddString("name", name);
	return request(message, info);
}


static port_id
service_port(const char* name)
{
	BMessage message(B_GET_LAUNCH_DATA);
	message.AddString("name", name);
	BMessage data;
	if (request(message, data) != B_OK)
		return -1;
	return data.GetInt32("port", -1);
}


static team_id
find_user_launch_daemon()
{
	int32 cookie = 0;
	team_info info;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "servers/launch_daemon") != NULL
			&& strstr(info.args, " user") != NULL) {
			return info.team;
		}
	}
	return -1;
}


/*!	One of the daemon's internal messages, with what such a message would
	say to do something: another port for the service \a index, a restart of
	the job \a index that does not run, an answer for the request \a index,
	the event of the desktop target.
*/
static void
fill_internal_message(BMessage& message, uint32 kind, int32 index)
{
	message.MakeEmpty();
	message.what = kind;
	switch (kind) {
		case kMsgUpdateDefaultPort:
			message.AddString("name", sServices[index % sServiceCount]);
			message.AddInt32("team", sTeams[index % sServiceCount]);
			message.AddInt32("port", sOwnPort);
			message.AddBool("tracked", (index / sServiceCount) % 2 != 0);
			break;
		case kMsgRestartJob:
			if (sIdleCount > 0)
				message.AddString("name", sIdleJobs[index % sIdleCount]);
			message.AddUInt32("generation", (index / 8) % 4);
			break;
		case kMsgSessionReply:
		{
			BMessage answer((uint32)B_OK);
			answer.AddString("job", kMarker);
			answer.AddString("target", kMarker);
			message.AddInt32("id", index);
			message.AddInt32("status", B_OK);
			message.AddMessage("reply", &answer);
			break;
		}
		case kMsgEventTriggered:
			message.AddString("owner", index % 2 == 0 ? "desktop"
				: sIdleCount > 0 ? sIdleJobs[0].String() : "desktop");
			message.AddString("event", "not an event");
			message.AddPointer("event", NULL);
			break;
	}
}


/*!	Checks that the daemon is as it was: the same team, answering, the
	ports of the services unchanged, none of the jobs that did not run
	launched.
*/
static void
check_unchanged(const char* after)
{
	// (the daemon handles its messages in the order they arrive: it has
	// seen what was sent before when it answers)
	BStringList jobs;
	status_t status = get_jobs(jobs);
	port_info portInfo;
	bool sameDaemon = get_port_info(sDaemonPort, &portInfo) == B_OK
		&& portInfo.team == sDaemonTeam;
	if (sSystemDaemon) {
		sameDaemon = sameDaemon
			&& find_port(B_LAUNCH_DAEMON_PORT_NAME) == sDaemonPort;
	}

	int32 changed = 0;
	for (int32 i = 0; i < sServiceCount; i++) {
		port_id port = service_port(sServices[i]);
		if (port != sPorts[i]) {
			printf("  port of %s: %" B_PRId32 " before, %" B_PRId32
				" now (ours is %" B_PRId32 ")\n", sServices[i].String(),
				sPorts[i], port, sOwnPort);
			changed++;
		}
	}

	snooze(300000);
	int32 launched = 0;
	for (int32 i = 0; i < sIdleCount; i++) {
		BMessage info;
		if (get_job_info(sIdleJobs[i], info) == B_OK
			&& info.GetBool("running")) {
			printf("  %s runs now\n", sIdleJobs[i].String());
			launched++;
		}
	}

	check(status == B_OK && jobs.CountStrings() == sJobCount && sameDaemon
			&& changed == 0 && launched == 0,
		"after %s: the launch_daemon is %s, answers (%s, %" B_PRId32
		" jobs, %" B_PRId32 " before), %" B_PRId32 " of %" B_PRId32
		" service ports changed, %" B_PRId32 " of %" B_PRId32 " idle jobs "
		"launched", after, sameDaemon ? "the same team" : "ANOTHER TEAM",
		strerror(status), jobs.CountStrings(), sJobCount, changed,
		sServiceCount, launched, sIdleCount);
}


/*!	Sends \a message as a reply: what is replied to is a message of our own
	that says it came from the daemon.
*/
static status_t
send_as_reply(BMessage& message)
{
	BMessage origin('orig');
	BMessage::Private originPrivate(origin);
	originPrivate.SetReply(sDaemonTeam, sDaemonPort, B_PREFERRED_TOKEN);
	originPrivate.GetMessageHeader()->flags |= MESSAGE_FLAG_WAS_DELIVERED;
	return origin.SendReply(&message);
}


// #pragma mark - 1. and 2.: written to the port


static void
test_port()
{
	int32 sent = 0;
	for (int32 kind = 0; kind < kInternalKindCount; kind++) {
		for (int32 index = 0; index < 64; index++) {
			BMessage message;
			fill_internal_message(message, kInternalKinds[kind], index);
			if (sDaemon.SendMessage(&message) == B_OK)
				sent++;
		}
	}
	printf("1. %" B_PRId32 " internal messages written to the port\n", sent);
	check_unchanged("messages written to the port");

	sent = 0;
	for (int32 kind = 0; kind < kInternalKindCount; kind++) {
		for (int32 index = 0; index < 64; index++) {
			BMessage message;
			fill_internal_message(message, kInternalKinds[kind], index);
			if (send_as_reply(message) == B_OK)
				sent++;
		}
	}
	printf("2. %" B_PRId32 " internal messages written to the port as "
		"replies\n", sent);
	check(sent > 0, "replies could be sent");
	check_unchanged("replies written to the port");
}


// #pragma mark - 3. the daemon as the address to reply to


static bool
job_enabled(const char* name)
{
	BMessage info;
	return get_job_info(name, info) == B_OK && info.GetBool("enabled");
}


static void
test_return_address()
{
	// the addresses in the daemon: its team with the preferred handler and
	// with the handler tokens there may be, and its port alone, with our
	// own team
	BMessenger addresses[34];
	int32 count = 0;
	for (int32 token = -2; token < 32; token++) {
		BMessenger::Private address(addresses[count++]);
		if (token == -2)
			address.SetTo(sDaemonTeam, sDaemonPort, B_PREFERRED_TOKEN);
		else if (token == -1)
			address.SetTo(getpid(), sDaemonPort, B_PREFERRED_TOKEN);
		else
			address.SetTo(sDaemonTeam, sDaemonPort, token);
	}

	int32 sent = 0;
	for (int32 i = 0; i < count; i++) {
		for (int32 kind = 0; kind < kInternalKindCount; kind++) {
			BMessage message;
			fill_internal_message(message, kInternalKinds[kind], i);
			if (sDaemon.SendMessage(&message, addresses[i]) == B_OK)
				sent++;
		}

		// requests whose replies depend on what is asked
		BMessage jobs(B_GET_LAUNCH_JOBS);
		jobs.AddInt32("user", getuid());
		if (sDaemon.SendMessage(&jobs, addresses[i]) == B_OK)
			sent++;
		BMessage data(B_GET_LAUNCH_DATA);
		data.AddInt32("user", getuid());
		data.AddString("name", sServices[0]);
		if (sDaemon.SendMessage(&data, addresses[i]) == B_OK)
			sent++;
	}
	printf("3. %" B_PRId32 " messages sent with the launch_daemon as the "
		"address to reply to\n", sent);
	check_unchanged("messages to be answered to the launch_daemon itself");

	// A request the daemon does act on for us, sent the same way, is not
	// acted on.
	if (sIdleCount == 0) {
		printf("   (no job that does not run: the request to disable one is "
			"left out)\n");
		return;
	}
	const char* job = sIdleJobs[sIdleCount - 1];

	for (int32 i = 0; i < count; i++) {
		BMessage disable(B_ENABLE_LAUNCH_JOB);
		disable.AddInt32("user", getuid());
		disable.AddString("name", job);
		disable.AddBool("enable", false);
		sDaemon.SendMessage(&disable, addresses[i]);
	}
	const bool still = job_enabled(job);
	check(still, "%s is %s after %" B_PRId32 " requests to disable it that "
		"were to be answered to the launch_daemon itself", job,
		still ? "still enabled" : "DISABLED", count);

	// the same request, answered to us
	BMessage disable(B_ENABLE_LAUNCH_JOB);
	disable.AddString("name", job);
	disable.AddBool("enable", false);
	BMessage reply;
	status_t status = request(disable, reply);
	const bool disabled = !job_enabled(job);

	BMessage enable(B_ENABLE_LAUNCH_JOB);
	enable.AddString("name", job);
	enable.AddBool("enable", true);
	status_t enableStatus = request(enable, reply);
	check(status == B_OK && disabled && enableStatus == B_OK
			&& job_enabled(job),
		"the same request, to be answered to this program, is granted "
		"(%s, %s), and the job enabled again (%s)", strerror(status),
		disabled ? "disabled" : "still enabled", strerror(enableStatus));
}


// #pragma mark - 4. while a request waits for the user launch_daemon


struct JobsRequest {
	BMessage	reply;
	status_t	status;
	bigtime_t	answered;
};


static status_t
jobs_request_thread(void* data)
{
	JobsRequest* jobsRequest = (JobsRequest*)data;

	BMessage message(B_GET_LAUNCH_JOBS);
	message.AddInt32("user", getuid());
	jobsRequest->status = sDaemon.SendMessage(&message, &jobsRequest->reply,
		5000000LL, 30000000LL);
	jobsRequest->answered = system_time();
	return B_OK;
}


static void
test_waiting_request()
{
	team_id userDaemon = find_user_launch_daemon();
	if (userDaemon < 0) {
		check(false, "no user launch_daemon runs");
		return;
	}

	JobsRequest jobsRequest;
	jobsRequest.status = B_NO_INIT;
	jobsRequest.answered = 0;

	kill(userDaemon, SIGSTOP);
	const bigtime_t start = system_time();

	thread_id thread = spawn_thread(jobs_request_thread, "jobs request",
		B_NORMAL_PRIORITY, &jobsRequest);
	resume_thread(thread);
	snooze(500000);
		// the daemon has the request now, and waits

	for (int32 id = 0; id < 4096; id++) {
		BMessage reply;
		fill_internal_message(reply, kMsgSessionReply, id);
		sDaemon.SendMessage(&reply);
		send_as_reply(reply);
	}
	snooze(1500000);

	const bool early = jobsRequest.answered != 0;
	const bigtime_t resumed = system_time();
	kill(userDaemon, SIGCONT);

	status_t result;
	wait_for_thread(thread, &result);

	printf("4. answers sent for a request that waits for the user "
		"launch_daemon\n");
	check(!early, "the request was answered %s the user launch_daemon "
		"ran again (after %" B_PRId64 " ms; it was stopped for %"
		B_PRId64 " ms)", early ? "before" : "after",
		(jobsRequest.answered - start) / 1000, (resumed - start) / 1000);

	bool marker = false;
	int32 count = 0;
	const char* job;
	for (int32 i = 0; jobsRequest.reply.FindString("job", i, &job) == B_OK;
			i++) {
		count++;
		if (strcmp(job, kMarker) == 0)
			marker = true;
	}
	check(jobsRequest.status == B_OK
			&& jobsRequest.reply.what == (uint32)B_OK && !marker
			&& count >= sJobCount,
		"the answer: %s, %s, %" B_PRId32 " jobs (%" B_PRId32 " before), "
		"%s what we sent", strerror(jobsRequest.status),
		strerror(jobsRequest.reply.what), count, sJobCount,
		marker ? "with" : "without");
	check_unchanged("answers for a waiting request");
}


// #pragma mark - 5. as the answer of a session's launch_daemon


/*!	Stands in for the launch_daemon of a session: answers what the system
	launch_daemon passes on with the code and the fields it is told to.
*/
class SessionLooper : public BLooper {
public:
	SessionLooper()
		:
		BLooper("test session daemon"),
		fKind(0),
		fIndex(0),
		fRequests(0)
	{
	}

	void SetAnswer(uint32 kind, int32 index)
	{
		fKind = kind;
		fIndex = index;
	}

	int32 Requests()
	{
		return atomic_get(&fRequests);
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case B_GET_LAUNCH_TARGETS:
			case B_GET_LAUNCH_JOBS:
			case B_GET_LAUNCH_LOG:
			{
				atomic_add(&fRequests, 1);
				BMessage answer;
				fill_internal_message(answer, fKind, fIndex);
				// what a list would have, and what it would not
				answer.AddString("job", kMarker);
				answer.AddString("target", kMarker);
				BMessage item;
				item.AddString("message", kMarker);
				answer.AddMessage("item", &item);
				answer.AddInt32("not asked for", 42);
				answer.AddPointer("pointer", this);
				message->SendReply(&answer);
				break;
			}
			default:
				// (events the system launch_daemon tells every session)
				break;
		}
	}

private:
	uint32	fKind;
	int32	fIndex;
	int32	fRequests;
};


/*!	Whether \a reply has only fields named \a allowed or \a also.
*/
static bool
only_fields(const BMessage& reply, const char* allowed, const char* also,
	BString& _other)
{
	char* name;
	type_code type;
	int32 count;
	for (int32 i = 0; reply.GetInfo(B_ANY_TYPE, i, &name, &type, &count)
			== B_OK; i++) {
		if (strcmp(name, allowed) != 0
			&& (also == NULL || strcmp(name, also) != 0)) {
			_other = name;
			return false;
		}
	}
	return true;
}


/*!	Runs in a child with a user ID of its own. Returns the number of
	failed checks.
*/
static int
session_child(uid_t user)
{
	if (setgid(user) != 0 || setuid(user) != 0) {
		printf("FAIL: can't become user %d: %s\n", (int)user,
			strerror(errno));
		return 1;
	}

	SessionLooper* looper = new SessionLooper;
	looper->Run();

	BMessage registration(B_REGISTER_SESSION_DAEMON);
	registration.AddInt32("user", user);
	registration.AddMessenger("daemon", BMessenger(looper));
	BMessage reply;
	status_t status = request(registration, reply);
	check(status == B_OK, "user %d registered a launch_daemon for its "
		"session: %s", (int)user, strerror(status));
	if (status != B_OK)
		return sFailures;

	static const uint32 kRequests[] = {
		B_GET_LAUNCH_JOBS, B_GET_LAUNCH_TARGETS, B_GET_LAUNCH_LOG
	};
	static const char* const kListFields[] = { "job", "target", "item" };
	static const uint32 kAnswerKinds[] = {
		kMsgUpdateDefaultPort, kMsgRestartJob, kMsgSessionReply,
		kMsgEventTriggered, kMsgInternalWake, (uint32)B_OK, 'abcd',
		B_QUIT_REQUESTED, B_LAUNCH_JOB, B_STOP_LAUNCH_JOB
	};

	int32 wrongKind = 0;
	int32 wrongFields = 0;
	int32 unanswered = 0;
	int32 asked = 0;
	for (uint32 k = 0; k < B_COUNT_OF(kAnswerKinds); k++) {
		for (uint32 r = 0; r < B_COUNT_OF(kRequests); r++) {
			looper->SetAnswer(kAnswerKinds[k], asked);

			BMessage message(kRequests[r]);
			message.AddInt32("user", user);
			BMessage result;
			status = sDaemon.SendMessage(&message, &result, 5000000LL,
				30000000LL);
			asked++;
			if (status != B_OK) {
				printf("  request %.4s with the answer %.4s: %s\n",
					(char*)&kRequests[r], (char*)&kAnswerKinds[k],
					strerror(status));
				unanswered++;
				continue;
			}

			// the code: B_OK or an error, never what the session said
			const bool okAnswer = kAnswerKinds[k] == (uint32)B_OK;
			const bool log = kRequests[r] == B_GET_LAUNCH_LOG;
			if ((int32)result.what > 0
				|| (!log && !okAnswer && result.what == (uint32)B_OK)) {
				printf("  request %.4s with the answer %.4s: the reply "
					"has the code %#" B_PRIx32 "\n", (char*)&kRequests[r],
					(char*)&kAnswerKinds[k], result.what);
				wrongKind++;
			}

			// the fields: those of the list
			BString other;
			bool fieldsOK;
			if (log) {
				fieldsOK = only_fields(result, "item", "user", other);
				BMessage userPart;
				if (fieldsOK && result.FindMessage("user", &userPart)
						== B_OK) {
					fieldsOK = okAnswer && userPart.what == (uint32)B_OK
						&& only_fields(userPart, "item", NULL, other);
				} else if (fieldsOK && okAnswer)
					fieldsOK = false;
			} else
				fieldsOK = only_fields(result, kListFields[r], NULL, other);
			if (!fieldsOK) {
				printf("  request %.4s with the answer %.4s: the reply "
					"has the field \"%s\", or the wrong user part\n",
					(char*)&kRequests[r], (char*)&kAnswerKinds[k],
					other.String());
				wrongFields++;
			}
		}
	}

	printf("5. %" B_PRId32 " requests answered by this program as the "
		"launch_daemon of the session of user %d (%" B_PRId32 " were "
		"passed on to it)\n", asked, (int)user, looper->Requests());
	check(looper->Requests() == asked && unanswered == 0,
		"every request was passed on and answered (%" B_PRId32
		" unanswered)", unanswered);
	check(wrongKind == 0, "%" B_PRId32 " replies have a code the session's "
		"launch_daemon chose", wrongKind);
	check(wrongFields == 0, "%" B_PRId32 " replies have fields that were "
		"not asked for", wrongFields);

	looper->Lock();
	looper->Quit();
	return sFailures;
}


static void
test_session_answers()
{
	// a user nobody else has, and no run of this test before
	const uid_t user = 20000 + getpid() % 10000;

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		sFailures = 0;
		int failures = session_child(user);
		fflush(stdout);
		_exit(failures > 100 ? 100 : failures);
	}

	int status = 0;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"the program that stood in for a session's launch_daemon ended "
		"with %d failed checks (status %#x)",
		WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
	check_unchanged("answers of a session's launch_daemon");
}


// #pragma mark -


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--port") == 0) {
		sDaemonPort = atoi(argv[2]);
		sSystemDaemon = false;
	} else if (argc != 1) {
		fprintf(stderr, "Usage: %s [ --port <port> ]\n", argv[0]);
		return 1;
	} else
		sDaemonPort = find_port(B_LAUNCH_DAEMON_PORT_NAME);

	port_info portInfo;
	if (sDaemonPort < 0 || get_port_info(sDaemonPort, &portInfo) != B_OK) {
		printf("FAIL: no launch_daemon\n");
		return 1;
	}
	sDaemonTeam = portInfo.team;
	BMessenger::Private daemonPrivate(sDaemon);
	daemonPrivate.SetTo(sDaemonTeam, sDaemonPort, B_PREFERRED_TOKEN);

	BStringList jobs;
	if (get_jobs(jobs) != B_OK || jobs.CountStrings() == 0) {
		printf("FAIL: no list of jobs\n");
		return 1;
	}
	sJobCount = jobs.CountStrings();

	// the services that run, with their team and port, and the enabled
	// jobs that don't run
	for (int32 i = 0; i < jobs.CountStrings(); i++) {
		BMessage info;
		if (get_job_info(jobs.StringAt(i), info) != B_OK)
			continue;

		if (!info.GetBool("running")) {
			if (sIdleCount < kMaxIdleJobs && info.GetBool("enabled"))
				sIdleJobs[sIdleCount++] = jobs.StringAt(i);
			continue;
		}

		if (!info.GetBool("service") || sServiceCount == kMaxServices)
			continue;

		port_id port = service_port(jobs.StringAt(i));
		if (port < 0)
			continue;

		sServices[sServiceCount] = jobs.StringAt(i);
		sTeams[sServiceCount] = info.GetInt32("team", -1);
		sPorts[sServiceCount] = port;
		sServiceCount++;
	}

	printf("launch_daemon team %" B_PRId32 " (%s), %" B_PRId32 " jobs, %"
		B_PRId32 " running services with a port, %" B_PRId32 " jobs that "
		"don't run\n", sDaemonTeam, sSystemDaemon ? "the system's"
			: "given by its port", sJobCount, sServiceCount, sIdleCount);
	if (sServiceCount == 0) {
		printf("FAIL: no running service with a port\n");
		return 1;
	}

	sOwnPort = create_port(1, "internal message test");

	test_port();
	test_return_address();
	if (sSystemDaemon) {
		test_waiting_request();
		test_session_answers();
	}

	delete_port(sOwnPort);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

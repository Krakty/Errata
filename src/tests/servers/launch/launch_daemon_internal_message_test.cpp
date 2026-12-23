/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The launch_daemon posts messages to itself from its helper threads:
	the port a service has got ('ldup'), a restart that is due ('ldrj'),
	the answer of a session's launch_daemon ('ldsr'), and an event that was
	triggered ('ldet'). It handles them only when it has posted them itself.

	This program is not the launch_daemon. It sends each of these messages
	to the port of the system launch_daemon, and checks that nothing changes:
	- the port the daemon reports for the running services is the same
	  before and after;
	- the jobs that do not run are not launched;
	- a request for the list of jobs that the daemon has passed on to the
	  user launch_daemon gets the answer of that one, and only when it has
	  answered;
	- the daemon is the same team afterwards, and answers.

	Run it in a desktop session of a test system: it stops the user
	launch_daemon for two seconds.
*/


#include <LaunchRoster.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <String.h>
#include <StringList.h>

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <LaunchDaemonDefs.h>
#include <MessengerPrivate.h>
#include <TokenSpace.h>


// the internal messages of the launch_daemon, see LaunchDaemon.h
static const uint32 kMsgEventTriggered = 'ldet';
static const uint32 kMsgRestartJob = 'ldrj';
static const uint32 kMsgUpdateDefaultPort = 'ldup';
static const uint32 kMsgSessionReply = 'ldsr';

static const char* kMarker = "x-vnd.test-not-a-job-of-the-session";
static const int32 kMaxServices = 8;
static const int32 kMaxIdleJobs = 32;

static int sFailures = 0;


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: ", ok ? "ok" : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);

	if (!ok)
		sFailures++;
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


static port_id
service_port(const char* name)
{
	BMessage data;
	if (BLaunchRoster().GetData(name, data) != B_OK)
		return -1;
	return data.GetInt32("port", -1);
}


struct JobsRequest {
	BMessenger	daemon;
	BMessage	reply;
	status_t	status;
	bigtime_t	answered;
};


static status_t
jobs_request_thread(void* data)
{
	JobsRequest* request = (JobsRequest*)data;

	BMessage message(BPrivate::B_GET_LAUNCH_JOBS);
	message.AddInt32("user", getuid());
	request->status = request->daemon.SendMessage(&message, &request->reply,
		5000000LL, 30000000LL);
	request->answered = system_time();
	return B_OK;
}


int
main()
{
	port_id daemonPort = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	port_info portInfo;
	if (daemonPort < 0 || get_port_info(daemonPort, &portInfo) != B_OK) {
		printf("FAIL: no launch_daemon\n");
		return 1;
	}
	const team_id daemonTeam = portInfo.team;

	BMessenger daemon;
	BMessenger::Private(daemon).SetTo(daemonTeam, daemonPort,
		B_PREFERRED_TOKEN);

	BLaunchRoster roster;
	BStringList jobs;
	if (roster.GetJobs(NULL, jobs) != B_OK || jobs.CountStrings() == 0) {
		printf("FAIL: no list of jobs\n");
		return 1;
	}

	// the services that run, with their team and port, and the jobs that
	// don't run
	BString services[kMaxServices];
	team_id teams[kMaxServices];
	port_id ports[kMaxServices];
	int32 serviceCount = 0;
	BString idleJobs[kMaxIdleJobs];
	int32 idleCount = 0;

	for (int32 i = 0; i < jobs.CountStrings(); i++) {
		BMessage info;
		if (roster.GetJobInfo(jobs.StringAt(i), info) != B_OK)
			continue;

		if (!info.GetBool("running")) {
			if (idleCount < kMaxIdleJobs)
				idleJobs[idleCount++] = jobs.StringAt(i);
			continue;
		}

		if (!info.GetBool("service") || serviceCount == kMaxServices)
			continue;

		port_id port = service_port(jobs.StringAt(i));
		if (port < 0)
			continue;

		services[serviceCount] = jobs.StringAt(i);
		teams[serviceCount] = info.GetInt32("team", -1);
		ports[serviceCount] = port;
		serviceCount++;
	}

	printf("launch_daemon team %" B_PRId32 ", %" B_PRId32 " jobs, %" B_PRId32
		" running services with a port, %" B_PRId32 " jobs that don't run\n",
		daemonTeam, jobs.CountStrings(), serviceCount, idleCount);
	if (serviceCount == 0) {
		printf("FAIL: no running service with a port\n");
		return 1;
	}

	// 1. the port of a service
	port_id ownPort = create_port(1, "internal message test");
	for (int32 i = 0; i < serviceCount; i++) {
		for (int32 tracked = 0; tracked < 2; tracked++) {
			BMessage update(kMsgUpdateDefaultPort);
			update.AddString("name", services[i]);
			update.AddInt32("team", teams[i]);
			update.AddInt32("port", ownPort);
			update.AddBool("tracked", tracked != 0);
			daemon.SendMessage(&update);
		}
	}

	// (the daemon handles its messages in the order they arrive: it has
	// seen the ones above when it answers)
	for (int32 i = 0; i < serviceCount; i++) {
		port_id port = service_port(services[i]);
		check(port == ports[i], "port of %s: %" B_PRId32 " before, %" B_PRId32
			" after (ours is %" B_PRId32 ")", services[i].String(), ports[i],
			port, ownPort);
	}

	// 2. a restart that is not due
	for (int32 i = 0; i < idleCount; i++) {
		for (uint32 generation = 0; generation < 4; generation++) {
			BMessage restart(kMsgRestartJob);
			restart.AddString("name", idleJobs[i]);
			restart.AddUInt32("generation", generation);
			daemon.SendMessage(&restart);
		}
	}
	snooze(1000000);

	int32 launched = 0;
	for (int32 i = 0; i < idleCount; i++) {
		BMessage info;
		if (roster.GetJobInfo(idleJobs[i], info) == B_OK
			&& info.GetBool("running")) {
			printf("  %s runs now\n", idleJobs[i].String());
			launched++;
		}
	}
	check(launched == 0, "%" B_PRId32 " of %" B_PRId32 " jobs that did not "
		"run were launched", launched, idleCount);

	// 3. an event that was not triggered
	BMessage event(kMsgEventTriggered);
	event.AddPointer("event", NULL);
	event.AddString("owner", "desktop");
	daemon.SendMessage(&event);

	// 4. the answer to a request that waits for the user launch_daemon
	team_id userDaemon = find_user_launch_daemon();
	if (userDaemon < 0) {
		check(false, "no user launch_daemon runs");
	} else {
		JobsRequest request;
		request.daemon = daemon;
		request.status = B_NO_INIT;
		request.answered = 0;

		kill(userDaemon, SIGSTOP);
		const bigtime_t start = system_time();

		thread_id thread = spawn_thread(jobs_request_thread, "jobs request",
			B_NORMAL_PRIORITY, &request);
		resume_thread(thread);
		snooze(500000);
			// the daemon has the request now, and waits

		BMessage answer((uint32)B_OK);
		answer.AddString("job", kMarker);
		for (int32 id = 0; id < 4096; id++) {
			BMessage reply(kMsgSessionReply);
			reply.AddInt32("id", id);
			reply.AddInt32("status", B_OK);
			reply.AddMessage("reply", &answer);
			daemon.SendMessage(&reply);
		}
		snooze(1500000);

		const bool early = request.answered != 0;
		const bigtime_t resumed = system_time();
		kill(userDaemon, SIGCONT);

		status_t result;
		wait_for_thread(thread, &result);

		check(!early, "the request was answered %s the user launch_daemon "
			"ran again (after %" B_PRId64 " ms; it was stopped for %"
			B_PRId64 " ms)", early ? "before" : "after",
			(request.answered - start) / 1000, (resumed - start) / 1000);

		bool marker = false;
		int32 count = 0;
		const char* job;
		for (int32 i = 0; request.reply.FindString("job", i, &job) == B_OK;
				i++) {
			count++;
			if (strcmp(job, kMarker) == 0)
				marker = true;
		}
		check(request.status == B_OK && request.reply.what == (uint32)B_OK
				&& !marker && count >= jobs.CountStrings(),
			"the answer: %s, %s, %" B_PRId32 " jobs (%" B_PRId32 " before), "
			"%s what we sent", strerror(request.status),
			strerror(request.reply.what), count, jobs.CountStrings(),
			marker ? "with" : "without");
	}

	// the daemon is the one it was, and answers
	BStringList after;
	status_t status = roster.GetJobs(NULL, after);
	port_id portAfter = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	check(status == B_OK && after.CountStrings() == jobs.CountStrings()
			&& portAfter == daemonPort
			&& get_port_info(portAfter, &portInfo) == B_OK
			&& portInfo.team == daemonTeam,
		"the launch_daemon afterwards: %s, %" B_PRId32 " jobs (%" B_PRId32
		" before), port %" B_PRId32 " (%" B_PRId32 " before)",
		strerror(status), after.CountStrings(), jobs.CountStrings(),
		portAfter, daemonPort);

	for (int32 i = 0; i < serviceCount; i++) {
		port_id port = service_port(services[i]);
		check(port == ports[i], "port of %s at the end: %" B_PRId32
			" (%" B_PRId32 " before)", services[i].String(), port, ports[i]);
	}

	delete_port(ownPort);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

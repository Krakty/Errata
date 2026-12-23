/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The system launch_daemon has threads wait for others on behalf of a
	request: for the user launch_daemon, which is asked for its part of the
	list of jobs, of targets and of the log, and for the registrar, which
	knows the port of an application that was launched. Their number is
	limited, however many requests arrive, and however long the others
	take to answer.

	Sends 500 requests of a kind at once, and checks that the launch_daemon
	never has more than a few dozen threads, and still answers:
	- the list of jobs, with the user launch_daemon running;
	- the same with the user launch_daemon stopped;
	- the note that an application was launched, with the registrar
	  stopped (the registrar sends that note, and the launch_daemon takes
	  it from the registrar only: sent by this program it is refused, and
	  must not cost a thread either).

	Run it in a desktop session of a test system: it stops the user
	launch_daemon and the registrar for a few seconds each.
*/


#include <LaunchRoster.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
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


static const int32 kRequests = 500;

// The launch_daemon limits each kind of waiting thread by itself (to 16
// and 8); what else it runs at the same time is a handful of threads.
static const int32 kMaxExtraThreads = 40;

static int sFailures = 0;
static team_id sDaemonTeam = -1;
static volatile bool sSampling = false;
static int32 sMaxThreads = 0;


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


static int32
count_threads(team_id team)
{
	int32 count = 0;
	int32 cookie = 0;
	thread_info info;
	while (get_next_thread_info(team, &cookie, &info) == B_OK)
		count++;
	return count;
}


static status_t
sampler_thread(void*)
{
	while (sSampling) {
		int32 count = count_threads(sDaemonTeam);
		if (count > sMaxThreads)
			sMaxThreads = count;
		snooze(2000);
	}
	return B_OK;
}


static team_id
find_team(const char* what, const char* argument)
{
	int32 cookie = 0;
	team_info info;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		const char* found = strstr(info.args, what);
		if (found == NULL)
			continue;

		const char* rest = found + strlen(what);
		if (argument == NULL ? rest[0] == '\0'
				: strstr(rest, argument) != NULL) {
			return info.team;
		}
	}
	return -1;
}


/*!	Has the launch_daemon answer a request that needs nobody else, and
	returns how long that took, or an error.
*/
static bigtime_t
time_answer(BMessenger& daemon)
{
	BMessage request(BPrivate::B_GET_LAUNCH_JOB_INFO);
	request.AddInt32("user", getuid());
	request.AddString("name", "x-vnd.haiku-registrar");

	const bigtime_t start = system_time();
	BMessage reply;
	status_t status = daemon.SendMessage(&request, &reply, 15000000LL,
		15000000LL);
	if (status != B_OK)
		return status;
	if (reply.what != (uint32)B_OK)
		return reply.what;
	return system_time() - start;
}


/*!	Sends \a request \c kRequests times, while a thread watches the
	number of threads of the launch_daemon, then waits for \a wait and has
	the daemon answer.
*/
static void
burst(const char* what, BMessenger& daemon, BMessage& request,
	int32 threadsBefore, bigtime_t wait)
{
	sMaxThreads = 0;
	sSampling = true;
	thread_id sampler = spawn_thread(sampler_thread, "sampler",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	resume_thread(sampler);

	int32 sent = 0;
	for (int32 i = 0; i < kRequests; i++) {
		if (daemon.SendMessage(&request, (BHandler*)NULL, 5000000LL) == B_OK)
			sent++;
	}

	const bigtime_t answer = time_answer(daemon);
	snooze(wait);

	sSampling = false;
	status_t result;
	wait_for_thread(sampler, &result);

	check(sent == kRequests, "%s: %" B_PRId32 " of %" B_PRId32 " requests "
		"sent", what, sent, kRequests);
	check(sMaxThreads > 0 && sMaxThreads <= threadsBefore + kMaxExtraThreads,
		"%s: the launch_daemon had at most %" B_PRId32 " threads (%" B_PRId32
		" before the test)", what, sMaxThreads, threadsBefore);
	check(answer >= 0 && answer < 10000000LL, "%s: the launch_daemon "
		"answered after the requests: %" B_PRId64 " ms%s%s", what,
		answer >= 0 ? answer / 1000 : -1, answer < 0 ? ", " : "",
		answer < 0 ? strerror(answer) : "");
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
	sDaemonTeam = portInfo.team;

	BMessenger daemon;
	BMessenger::Private(daemon).SetTo(sDaemonTeam, daemonPort,
		B_PREFERRED_TOKEN);

	const team_id userDaemon = find_team("servers/launch_daemon", " user");
	const team_id registrar = find_team("/boot/system/servers/registrar",
		NULL);
	if (userDaemon < 0 || registrar < 0) {
		printf("FAIL: no user launch_daemon (%" B_PRId32 ") or no registrar "
			"(%" B_PRId32 ")\n", userDaemon, registrar);
		return 1;
	}

	const int32 threadsBefore = count_threads(sDaemonTeam);
	printf("launch_daemon team %" B_PRId32 " with %" B_PRId32 " threads, "
		"user launch_daemon %" B_PRId32 ", registrar %" B_PRId32 "\n",
		sDaemonTeam, threadsBefore, userDaemon, registrar);

	BMessage list(BPrivate::B_GET_LAUNCH_JOBS);
	list.AddInt32("user", getuid());

	// 1. lists, which the user launch_daemon answers
	burst("list", daemon, list, threadsBefore, 1000000);

	// 2. lists, which nobody answers
	kill(userDaemon, SIGSTOP);
	burst("list, user launch_daemon stopped", daemon, list, threadsBefore,
		2000000);
	kill(userDaemon, SIGCONT);

	// 3. launched applications, which the registrar would be asked about
	// if it had reported them
	BMessage launched(B_SOME_APP_LAUNCHED);
	launched.AddInt32("be:team", getpid());
	launched.AddString("be:signature", "application/x-vnd.haiku-registrar");
	kill(registrar, SIGSTOP);
	burst("launched application, registrar stopped", daemon, launched,
		threadsBefore, 2000000);
	kill(registrar, SIGCONT);

	// when everybody answers again, the threads end
	int32 threadsAfter = 0;
	for (int32 i = 0; i < 40; i++) {
		threadsAfter = count_threads(sDaemonTeam);
		if (threadsAfter <= threadsBefore + 2)
			break;
		snooze(500000);
	}
	check(threadsAfter <= threadsBefore + 2, "the launch_daemon has %" B_PRId32
		" threads afterwards (%" B_PRId32 " before)", threadsAfter,
		threadsBefore);

	BStringList jobs;
	status_t status = BLaunchRoster().GetJobs(NULL, jobs);
	check(status == B_OK && jobs.CountStrings() > 0, "the list of jobs "
		"afterwards: %s, %" B_PRId32 " jobs", strerror(status),
		jobs.CountStrings());

	port_id portAfter = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	check(portAfter == daemonPort, "the launch_daemon is the same: port %"
		B_PRId32 " (%" B_PRId32 " before)", portAfter, daemonPort);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

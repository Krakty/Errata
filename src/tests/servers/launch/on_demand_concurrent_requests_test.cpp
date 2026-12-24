/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Several programs ask for a service that the launch_daemon starts on
	demand, at the same moment and while it is not running. Each of them
	must get a valid BMessenger for it.

	Only the first one used to: its request triggered the demand event of
	the job, and the launch that follows from that reaches the daemon as a
	message, behind the requests of the others that are in its port
	already. Those found the event triggered, which the daemon took for
	"not launched on demand", and were told that there is no such job.
	Their BMessenger was invalid, and a client of the midi_server, for
	instance, could not send a single request.

	The test starts the clients, lets them all go at once, and reports
	what each of them got. So that it does not depend on who is faster,
	the launch_daemon is stopped (SIGSTOP) while the clients send their
	requests, for a second, and continued when all of them are in its
	port. That needs root; without, or with "nostop", the clients are only
	started together, and the test can pass by luck on a daemon that has
	the defect.

	It does not stop the service: that it is not running is for the caller
	to see to (a freshly booted system, for the midi_server), and the test
	says if it was.

	usage: on_demand_concurrent_requests_test [nostop] [clients [signature]]
	Exit status: 0 all clients got a valid messenger, 1 not all,
	2 the service was running already, or the test could not be set up.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Messenger.h>
#include <OS.h>
#include <Roster.h>

#include <LaunchDaemonDefs.h>


static const char* const kDefaultSignature
	= "application/x-vnd.haiku-midi_server";
static const int kMaxClients = 64;

static team_id sStoppedDaemon = -1;


static void
continue_daemon()
{
	if (sStoppedDaemon >= 0)
		kill(sStoppedDaemon, SIGCONT);
	sStoppedDaemon = -1;
}


static void
continue_daemon_and_exit(int)
{
	continue_daemon();
	_exit(2);
}


/*!	Stops the launch_daemon that answers the requests for launch data.
	Returns whether it did.
*/
static bool
stop_daemon()
{
	port_info info;
	port_id port = find_port(B_LAUNCH_DAEMON_PORT_NAME);
	if (port < 0 || get_port_info(port, &info) != B_OK)
		return false;

	// whatever happens to us, the daemon must go on
	atexit(continue_daemon);
	signal(SIGINT, continue_daemon_and_exit);
	signal(SIGTERM, continue_daemon_and_exit);
	signal(SIGHUP, continue_daemon_and_exit);

	sStoppedDaemon = info.team;
	if (kill(info.team, SIGSTOP) != 0) {
		sStoppedDaemon = -1;
		return false;
	}
	return true;
}


/*!	Waits until the parent closes the pipe, then makes the messenger. */
static int
client(const char* signature)
{
	char c;
	while (read(STDIN_FILENO, &c, 1) < 0 && errno == EINTR) {
	}

	bigtime_t start = system_time();
	status_t error = B_OK;
	BMessenger messenger(signature, -1, &error);
	bool valid = messenger.IsValid();
	printf("  client %d: %s, team %d, %s, after %d ms\n", (int)getpid(),
		valid ? "valid" : "INVALID", (int)messenger.Team(), strerror(error),
		(int)((system_time() - start) / 1000));
	fflush(stdout);
	return valid ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "client") == 0)
		return client(argv[2]);

	bool stop = true;
	if (argc > 1 && strcmp(argv[1], "nostop") == 0) {
		stop = false;
		argc--;
		argv++;
	}

	int count = argc > 1 ? atoi(argv[1]) : 8;
	const char* signature = argc > 2 ? argv[2] : kDefaultSignature;
	if (count < 2 || count > kMaxClients) {
		fprintf(stderr, "usage: %s [nostop] [clients (2 to %d) [signature]]\n",
			argv[0], kMaxClients);
		return 2;
	}

	if (be_roster->IsRunning(signature)) {
		printf("SKIP: %s is running already\n", signature);
		return 2;
	}

	// All clients wait for the same pipe to be closed.
	int startPipe[2];
	if (pipe(startPipe) != 0) {
		perror("pipe");
		return 2;
	}

	pid_t clients[kMaxClients];
	for (int i = 0; i < count; i++) {
		fflush(stdout);
		clients[i] = fork();
		if (clients[i] < 0) {
			perror("fork");
			return 2;
		}
		if (clients[i] == 0) {
			dup2(startPipe[0], STDIN_FILENO);
			close(startPipe[0]);
			close(startPipe[1]);
			execl(argv[0], argv[0], "client", signature, (char*)NULL);
			_exit(127);
		}
	}
	close(startPipe[0]);

	// let them all get to their read()
	snooze(500000);

	// With the daemon stopped all requests are in its port before it looks
	// at the first one.
	bool stopped = stop && stop_daemon();
	printf("launch_daemon %s\n", stopped ? "stopped while the clients send "
		"their requests" : "not stopped: the requests may or may not come "
		"together");
	fflush(stdout);

	close(startPipe[1]);

	if (stopped) {
		snooze(1000000);
		continue_daemon();
	}

	int valid = 0;
	for (int i = 0; i < count; i++) {
		int status;
		while (waitpid(clients[i], &status, 0) < 0 && errno == EINTR) {
		}
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
			valid++;
	}

	// A client has its messenger as soon as the service has its ports;
	// the roster knows the service a moment later.
	bool running = false;
	for (int i = 0; i < 100 && !running; i++) {
		running = be_roster->IsRunning(signature);
		if (!running)
			snooze(100000);
	}
	printf("%d of %d clients got a valid messenger; %s is %srunning\n", valid,
		count, signature, running ? "" : "not ");
	if (valid != count || !running) {
		printf("FAILED\n");
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

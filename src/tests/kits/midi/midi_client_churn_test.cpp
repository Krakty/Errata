/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Starts MIDI clients and gets rid of them in all the rude ways, round
	after round, and checks after each round that a client started fresh
	still gets everything it asks the midi_server for.

	In every round three clients ("victims") each create a number of
	registered endpoints and connect them. Then

	- one is stopped (SIGSTOP), so that it stays registered but does not
	  take the notifications that the midi_server sends it any more,
	- one is killed (SIGKILL),
	- one returns from main() without releasing a single endpoint.

	Right after that a fresh client must be able to register, create a
	producer and a consumer, connect them, get a note from the one to the
	other, and it must see the endpoints of the victims that are gone
	leave the roster. The stopped victim is killed at the end of the round,
	and its endpoints must be gone in the next one.

	The midi_server used to learn that a client had died only when a
	notification could not be delivered to it, and then posted one message
	per endpoint of that client to its own message port, from the thread
	that reads that port. With more endpoints than the port has room for
	(200) it waited two seconds for itself for each further one, answered
	nobody in the meantime ("Cannot send request to midi_server" in every
	client), and kept the endpoints it could not post a message for
	forever. That is why the default is 260 endpoints per victim.

	usage: midi_client_churn_test [rounds [endpoints per victim]]
*/


#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <MidiConsumer.h>
#include <MidiProducer.h>
#include <MidiRoster.h>
#include <OS.h>


static const char* const kNamePrefix = "churn";

// How long a victim may take to create its endpoints, and a fresh client
// for all of its work. Both take a second or two on an idle machine.
static const bigtime_t kVictimTimeout = 180 * 1000000LL;
static const bigtime_t kFreshTimeout = 60 * 1000000LL;

// How long the fresh client waits for its note, and for the endpoints of
// dead clients to leave the roster.
static const bigtime_t kNoteTimeout = 5 * 1000000LL;
static const bigtime_t kStaleTimeout = 15 * 1000000LL;


// #pragma mark - victim


/*!	Creates \a count registered endpoints, producers and consumers in
	turn, each consumer connected to the producer before it, reports how
	many of them the midi_server accepted, and then waits for the parent
	to close the pipe (or to stop or kill us).
*/
static int
victim(int count)
{
	int valid = 0;
	BMidiLocalProducer* producer = NULL;

	for (int i = 0; i < count; i++) {
		char name[64];
		snprintf(name, sizeof(name), "%s-%d-%d", kNamePrefix, (int)getpid(),
			i);

		if (i % 2 == 0) {
			producer = new BMidiLocalProducer(name);
			if (producer->IsValid() && producer->Register() == B_OK)
				valid++;
		} else {
			BMidiLocalConsumer* consumer = new BMidiLocalConsumer(name);
			if (consumer->IsValid() && consumer->Register() == B_OK
				&& producer->Connect(consumer) == B_OK) {
				valid++;
			}
		}
	}

	printf("ready %d\n", valid);
	fflush(stdout);

	char c;
	while (read(STDIN_FILENO, &c, 1) < 0 && errno == EINTR) {
	}

	// Nothing is released: the endpoints are left to the midi_server.
	return 0;
}


// #pragma mark - fresh client


class NoteCatcher : public BMidiLocalConsumer {
public:
	NoteCatcher(const char* name)
		:
		BMidiLocalConsumer(name),
		fNotes(create_sem(0, "notes"))
	{
	}

	virtual void NoteOn(uchar channel, uchar note, uchar velocity,
		bigtime_t time)
	{
		release_sem(fNotes);
	}

	sem_id	fNotes;

protected:
	virtual ~NoteCatcher()
	{
		delete_sem(fNotes);
	}
};


static bool
check(const char* what, bool ok, bigtime_t since)
{
	printf("  %-44s %s (%" B_PRIdBIGTIME " ms)\n", what, ok ? "ok" : "FAILED",
		(system_time() - since) / 1000);
	fflush(stdout);
	return ok;
}


/*!	Counts the endpoints on the roster that one of the given teams
	created as a victim.
*/
static int
count_endpoints_of(int teamCount, char** teams)
{
	int count = 0;
	int32 id = 0;
	BMidiEndpoint* endpoint;
	while ((endpoint = BMidiRoster::NextEndpoint(&id)) != NULL) {
		for (int i = 0; i < teamCount; i++) {
			char prefix[64];
			snprintf(prefix, sizeof(prefix), "%s-%s-", kNamePrefix, teams[i]);
			if (strncmp(endpoint->Name(), prefix, strlen(prefix)) == 0) {
				count++;
				break;
			}
		}
		endpoint->Release();
	}

	return count;
}


/*!	What a client that knows nothing of the others does. \a teams are the
	victims that are gone: none of their endpoints may stay on the roster.
*/
static int
fresh(int teamCount, char** teams)
{
	bool ok = true;
	bigtime_t start = system_time();

	BMidiRoster::MidiRoster();
	check("register with the midi_server", true, start);

	bigtime_t time = system_time();
	BMidiLocalProducer* producer = new BMidiLocalProducer("churn fresh out");
	NoteCatcher* consumer = new NoteCatcher("churn fresh in");
	ok = check("create a producer", producer->IsValid(), time) && ok;
	ok = check("create a consumer", consumer->IsValid(), time) && ok;

	time = system_time();
	ok = check("register the producer", producer->Register() == B_OK, time)
		&& ok;
	ok = check("register the consumer", consumer->Register() == B_OK, time)
		&& ok;

	time = system_time();
	ok = check("connect them", producer->Connect(consumer) == B_OK, time)
		&& ok;

	time = system_time();
	producer->SprayNoteOn(0, 60, 100, 0);
	ok = check("a note arrives", acquire_sem_etc(consumer->fNotes, 1,
		B_RELATIVE_TIMEOUT, kNoteTimeout) == B_OK, time) && ok;

	time = system_time();
	int stale;
	while ((stale = count_endpoints_of(teamCount, teams)) > 0
		&& system_time() - time < kStaleTimeout) {
		snooze(100000);
	}
	ok = check("no endpoint of a dead client is left", stale == 0, time) && ok;
	if (stale != 0)
		printf("  %d endpoints of dead clients are still there\n", stale);

	time = system_time();
	ok = check("disconnect them", producer->Disconnect(consumer) == B_OK, time)
		&& ok;

	producer->Release();
	consumer->Release();

	check("fresh client, all together", ok, start);
	return ok ? 0 : 1;
}


// #pragma mark - the test


struct Victim {
	pid_t	pid;
	int		toChild;
	int		fromChild;
};


static bool
start_victim(const char* self, int count, Victim& victim)
{
	int toChild[2];
	int fromChild[2];
	if (pipe(toChild) != 0 || pipe(fromChild) != 0) {
		perror("pipe");
		return false;
	}

	char countString[16];
	snprintf(countString, sizeof(countString), "%d", count);

	victim.pid = fork();
	if (victim.pid < 0) {
		perror("fork");
		return false;
	}

	if (victim.pid == 0) {
		dup2(toChild[0], STDIN_FILENO);
		dup2(fromChild[1], STDOUT_FILENO);
		close(toChild[0]);
		close(toChild[1]);
		close(fromChild[0]);
		close(fromChild[1]);
		execl(self, self, "victim", countString, (char*)NULL);
		_exit(127);
	}

	close(toChild[0]);
	close(fromChild[1]);
	victim.toChild = toChild[1];
	victim.fromChild = fromChild[0];

	// A victim learns that it shall leave when its pipe is closed, so
	// no child started later may hold on to our end of it.
	fcntl(victim.toChild, F_SETFD, FD_CLOEXEC);
	fcntl(victim.fromChild, F_SETFD, FD_CLOEXEC);
	return true;
}


/*!	Waits until the victim says how many endpoints it has, and returns
	that number, or -1.
*/
static int
wait_for_victim(Victim& victim)
{
	char line[64];
	size_t length = 0;
	bigtime_t end = system_time() + kVictimTimeout;

	while (length < sizeof(line) - 1) {
		bigtime_t left = end - system_time();
		if (left <= 0)
			return -1;

		struct pollfd pollFD;
		pollFD.fd = victim.fromChild;
		pollFD.events = POLLIN;
		pollFD.revents = 0;
		int result = poll(&pollFD, 1, left / 1000 + 1);
		if (result < 0 && errno == EINTR)
			continue;
		if (result <= 0)
			return -1;

		ssize_t bytes = read(victim.fromChild, line + length, 1);
		if (bytes < 0 && errno == EINTR)
			continue;
		if (bytes <= 0)
			return -1;
		if (line[length] == '\n')
			break;
		length++;
	}
	line[length] = '\0';

	int valid;
	if (sscanf(line, "ready %d", &valid) != 1)
		return -1;
	return valid;
}


static void
forget_victim(Victim& victim)
{
	close(victim.toChild);
	close(victim.fromChild);

	int status;
	while (waitpid(victim.pid, &status, 0) < 0 && errno == EINTR) {
	}
}


/*!	Runs a fresh client that also checks that the endpoints of the given
	teams are gone. Returns whether it was content, and in time.
*/
static bool
run_fresh(const char* self, int teamCount, pid_t* teams)
{
	char teamStrings[8][16];
	char* arguments[8 + 3];
	int argumentCount = 0;
	arguments[argumentCount++] = (char*)self;
	arguments[argumentCount++] = (char*)"fresh";
	for (int i = 0; i < teamCount && i < 8; i++) {
		snprintf(teamStrings[i], sizeof(teamStrings[i]), "%d", (int)teams[i]);
		arguments[argumentCount++] = teamStrings[i];
	}
	arguments[argumentCount] = NULL;

	fflush(stdout);
	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		return false;
	}

	if (pid == 0) {
		execv(self, arguments);
		_exit(127);
	}

	bigtime_t end = system_time() + kFreshTimeout;
	while (true) {
		int status;
		pid_t result = waitpid(pid, &status, WNOHANG);
		if (result == pid) {
			if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
				return true;
			printf("  the fresh client failed (wait status 0x%x)\n", status);
			return false;
		}
		if (result < 0 && errno != EINTR) {
			perror("waitpid");
			return false;
		}

		if (system_time() > end) {
			printf("  the fresh client is not done after %" B_PRIdBIGTIME
				" s: killed\n", kFreshTimeout / 1000000);
			kill(pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
			}
			return false;
		}

		snooze(50000);
	}
}


int
main(int argc, char** argv)
{
	if (argc >= 3 && strcmp(argv[1], "victim") == 0)
		return victim(atoi(argv[2]));
	if (argc >= 2 && strcmp(argv[1], "fresh") == 0)
		return fresh(argc - 2, argv + 2);

	int rounds = argc > 1 ? atoi(argv[1]) : 10;
	int count = argc > 2 ? atoi(argv[2]) : 260;
	if (rounds <= 0 || count <= 0) {
		fprintf(stderr, "usage: %s [rounds [endpoints per victim]]\n",
			argv[0]);
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);

	int failedRounds = 0;
	pid_t stoppedBefore = -1;
		// the stopped victim of the round before, killed since

	// The midi_server is started on demand. Of several clients that ask
	// for it at the same moment while it is not running yet, one may be
	// told that there is none, and then cannot send a single request. That
	// is a matter of the launch_daemon, not of the midi_server, so let one
	// client start the server before the victims come in threes.
	printf("-- before\n");
	if (!run_fresh(argv[0], 0, NULL))
		failedRounds++;

	for (int round = 1; round <= rounds; round++) {
		printf("-- round %d\n", round);
		bool ok = true;
		bigtime_t start = system_time();

		// three victims, started together
		enum { kStopped, kKilled, kExited, kVictimCount };
		static const char* const kFate[kVictimCount]
			= {"stopped", "killed", "exited"};
		Victim victims[kVictimCount];
		bool started[kVictimCount];

		for (int i = 0; i < kVictimCount; i++)
			started[i] = start_victim(argv[0], count, victims[i]);

		for (int i = 0; i < kVictimCount; i++) {
			if (!started[i]) {
				ok = false;
				continue;
			}

			int valid = wait_for_victim(victims[i]);
			if (valid != count) {
				printf("  the client to be %s (team %d) got %d of %d "
					"endpoints: FAILED\n", kFate[i], (int)victims[i].pid,
					valid, count);
				ok = false;
			}
		}
		printf("  3 clients with %d endpoints each: %s (%" B_PRIdBIGTIME
			" ms)\n", count, ok ? "ok" : "FAILED",
			(system_time() - start) / 1000);

		// One does not listen any more, one is killed, one leaves.
		pid_t gone[3];
		int goneCount = 0;
		if (stoppedBefore >= 0)
			gone[goneCount++] = stoppedBefore;

		if (started[kStopped])
			kill(victims[kStopped].pid, SIGSTOP);

		if (started[kKilled]) {
			kill(victims[kKilled].pid, SIGKILL);
			forget_victim(victims[kKilled]);
			gone[goneCount++] = victims[kKilled].pid;
		}

		if (started[kExited]) {
			forget_victim(victims[kExited]);
			gone[goneCount++] = victims[kExited].pid;
		}

		ok = run_fresh(argv[0], goneCount, gone) && ok;

		stoppedBefore = -1;
		if (started[kStopped]) {
			kill(victims[kStopped].pid, SIGKILL);
			forget_victim(victims[kStopped]);
			stoppedBefore = victims[kStopped].pid;
		}

		printf("  round %d: %s (%" B_PRIdBIGTIME " ms)\n", round,
			ok ? "ok" : "FAILED", (system_time() - start) / 1000);
		if (!ok)
			failedRounds++;
	}

	// The last stopped victim must be gone as well, and after all of this
	// a client must still find a working server.
	printf("-- afterwards\n");
	if (!run_fresh(argv[0], stoppedBefore >= 0 ? 1 : 0, &stoppedBefore))
		failedRounds++;

	if (failedRounds > 0) {
		printf("FAILED: %d of %d rounds (and the checks before and afterwards)\n",
			failedRounds, rounds);
		return 1;
	}

	printf("PASSED: %d rounds, %d endpoints per client\n", rounds, count);
	return 0;
}

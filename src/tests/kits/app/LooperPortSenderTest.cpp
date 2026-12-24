/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BLooper records for every message it reads from its port who wrote it
	(BMessage::Private::GetPortSender()). The record has to be that of the
	very message, also when another team reads from the same port.

	A looper gets three kinds of messages at the same time, all of the same
	size: 'chld' from a child team with another effective user, 'self' from
	this team through the port, and 'drct' put into its queue directly.
	Meanwhile a second child reads from the looper's port as fast as it
	can, and takes messages away. Every message the looper does get has to
	have the record of its kind: the child and its user, this team and its
	user, or none.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>

#include <MessagePrivate.h>
#include <MessengerPrivate.h>
#include <TokenSpace.h>


port_id _get_looper_port_(const BLooper* looper);


static const uid_t kOtherUser = 4711;
static const int32 kRounds = 400;
static const int32 kBurst = 8;

static int32 sChild = -1;
static uid_t sChildUser = (uid_t)-1;
static int32 sReceived[3];
static int32 sWrong[3];
static int32 sUnknown;


class TestLooper : public BLooper {
public:
	TestLooper()
		:
		BLooper("port sender test", B_NORMAL_PRIORITY, 100)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		team_id team = -1;
		uid_t user = (uid_t)-1;
		const bool fromPort
			= BMessage::Private(message).GetPortSender(team, user);

		int32 kind;
		bool right;
		switch (message->what) {
			case 'chld':
				kind = 0;
				right = fromPort && team == sChild && user == sChildUser;
				break;
			case 'self':
				kind = 1;
				right = fromPort && team == getpid() && user == geteuid();
				break;
			case 'drct':
				kind = 2;
				right = !fromPort;
				break;
			default:
				BLooper::MessageReceived(message);
				return;
		}

		atomic_add(&sReceived[kind], 1);
		if (!right) {
			if (atomic_add(&sWrong[kind], 1) < 5) {
				printf("  a '%.4s' message with %s record: team %" B_PRId32
					", user %d\n", (char*)&message->what,
					fromPort ? "the" : "no", team, (int)user);
			}
		}
		if (fromPort && team == -1)
			atomic_add(&sUnknown, 1);
	}
};


static status_t
send_through_port(port_id port, team_id team, uint32 what)
{
	// (the preferred token is no direct target: this goes through the port)
	BMessenger target;
	BMessenger::Private targetPrivate(target);
	targetPrivate.SetTo(team, port, B_PREFERRED_TOKEN);
	BMessage message(what);
	return target.SendMessage(&message, (BHandler*)NULL, 1000000);
}


int
main()
{
	TestLooper* looper = new TestLooper;
	looper->Run();

	const team_id self = getpid();
	const port_id port = _get_looper_port_(looper);
	const bool root = geteuid() == 0;

	// the other reader of the port
	pid_t thief = fork();
	if (thief == 0) {
		char buffer[1024];
		int32 code;
		while (true) {
			if (read_port_etc(port, &code, buffer, sizeof(buffer),
					B_RELATIVE_TIMEOUT, 100) < 0
				&& getppid() != self) {
				break;
			}
		}
		_exit(0);
	}

	// the sender with another user
	int go[2];
	if (pipe(go) != 0)
		return 1;
	pid_t child = fork();
	if (child == 0) {
		close(go[1]);
		if (root && seteuid(kOtherUser) != 0)
			_exit(2);
		char byte;
		while (read(go[0], &byte, 1) == 1) {
			for (int32 i = 0; i < kBurst; i++)
				send_through_port(port, self, 'chld');
		}
		_exit(0);
	}
	sChild = child;
	sChildUser = root ? kOtherUser : geteuid();

	for (int32 round = 0; round < kRounds; round++) {
		write(go[1], "g", 1);
		for (int32 i = 0; i < kBurst; i++) {
			send_through_port(port, self, 'self');
			looper->PostMessage('drct', looper);
		}
		if (round % 8 == 0)
			snooze(1000);
	}
	close(go[1]);

	int status;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	snooze(500000);
	kill(thief, SIGKILL);
	while (waitpid(thief, &status, 0) < 0 && errno == EINTR)
		;
	snooze(500000);

	const int32 sent = kRounds * kBurst;
	int failures = 0;
	static const char* const kNames[] = {
		"from the other team", "from this team through the port",
		"put into the queue directly"
	};
	for (int32 kind = 0; kind < 3; kind++) {
		bool ok = sWrong[kind] == 0 && sReceived[kind] > 0;
		if (kind == 2)
			ok = ok && sReceived[kind] == sent;
		printf("%s: %" B_PRId32 " of %" B_PRId32 " messages %s arrived, %"
			B_PRId32 " with a wrong record\n", ok ? "ok" : "FAIL",
			sReceived[kind], sent, kNames[kind], sWrong[kind]);
		if (!ok)
			failures++;
	}
	const int32 taken = 2 * sent - sReceived[0] - sReceived[1];
	printf("%s: the other reader took %" B_PRId32 " messages from the port; "
		"%" B_PRId32 " records without a known sender\n",
		sUnknown == 0 ? "ok" : "FAIL", taken, sUnknown);
	if (sUnknown != 0)
		failures++;
	if (taken == 0) {
		printf("note: the other reader took nothing, this run did not test "
			"a shared port\n");
	}

	looper->Lock();
	looper->Quit();

	if (failures > 0) {
		printf("FAILED: %d checks (child %d, user %d)\n", failures,
			(int)child, (int)sChildUser);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

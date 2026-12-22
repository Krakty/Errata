/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku ticket #4397: Pairs compares the two cards turned last half a
	second after the second one, with a BMessageRunner. Starting a new game,
	or a smaller one, before that compare arrived let it work on the new board:
	it finished pairs of the old game in the new one, and on a smaller board
	it showed buttons past the end of the button list and crashed.

	The test launches Pairs (the given binary, or the installed one), turns
	two cards of an 8x8 board through the window's own messages, and right
	away switches to a 4x4 board. Pairs must still be running a second later.
	This is done a few times, since two cards that are a pair do not show
	the crash. A crashed Pairs is killed at the end.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Entry.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>


static const char* kPairsSignature = "application/x-vnd.Haiku-Pairs";
static const uint32 kMsgDifficulty = 'MGdf';
static const uint32 kMsgNewGame = 'MGnw';
static const uint32 kMsgCardButton = 'card';


static status_t
send_to_window(BMessenger& app, BMessage& message)
{
	message.AddSpecifier("Window", (int32)0);
	BMessage reply;
	return app.SendMessage(&message, &reply, 2000000, 2000000);
}


static status_t
set_board(BMessenger& app, int32 rows, int32 cols)
{
	BMessage message(kMsgDifficulty);
	message.AddInt32("rows", rows);
	message.AddInt32("cols", cols);
	return send_to_window(app, message);
}


static status_t
turn_card(BMessenger& app, int32 button)
{
	BMessage message(kMsgCardButton);
	message.AddInt32("button number", button);
	return send_to_window(app, message);
}


static bool
is_alive(team_id team)
{
	team_info info;
	return get_team_info(team, &info) == B_OK;
}


/*!	A crashed window thread leaves the team around (the debug server holds
	it), so the window is asked for its frame as well.
*/
static bool
is_responsive(BMessenger& app, team_id team)
{
	if (!is_alive(team))
		return false;

	BMessage message(B_GET_PROPERTY);
	message.AddSpecifier("Frame");
	message.AddSpecifier("Window", (int32)0);
	BMessage reply;
	if (app.SendMessage(&message, &reply, 2000000, 2000000) != B_OK)
		return false;

	BRect frame;
	return reply.FindRect("result", &frame) == B_OK;
}


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "/boot/system/demos/Pairs";

	BApplication app("application/x-vnd.RenkuOS-PairsStaleCompareTest");

	if (be_roster->IsRunning(kPairsSignature)) {
		fprintf(stderr, "Pairs is already running, quit it first\n");
		return 2;
	}

	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK) {
		fprintf(stderr, "no Pairs binary at %s\n", path);
		return 2;
	}

	team_id team;
	status_t status = be_roster->Launch(&ref, (BMessage*)NULL, &team);
	if (status != B_OK) {
		fprintf(stderr, "could not launch %s: %s\n", path, strerror(status));
		return 2;
	}
	snooze(1000000);

	BMessenger pairs(NULL, team);
	int failures = 0;
	int checks = 0;

	// pairs of buttons beyond the 16 buttons of a 4x4 board
	const int32 cards[][2] = { { 45, 46 }, { 47, 48 }, { 60, 61 } };
	for (size_t i = 0; i < sizeof(cards) / sizeof(cards[0]); i++) {
		if (set_board(pairs, 8, 8) != B_OK) {
			printf("FAIL: could not set an 8x8 board (trial %zu)\n", i + 1);
			failures++;
			break;
		}
		turn_card(pairs, cards[i][0]);
		turn_card(pairs, cards[i][1]);
		set_board(pairs, 4, 4);
		snooze(1500000);

		checks++;
		if (is_responsive(pairs, team)) {
			printf("PASS: Pairs survives a 4x4 board after turning cards "
				"%" B_PRId32 " and %" B_PRId32 " of an 8x8 board\n",
				cards[i][0], cards[i][1]);
		} else {
			printf("FAIL: Pairs died after turning cards %" B_PRId32 " and "
				"%" B_PRId32 " of an 8x8 board and switching to 4x4\n",
				cards[i][0], cards[i][1]);
			failures++;
			break;
		}
	}

	if (failures == 0) {
		// same with "New game" on a board of the same size
		BMessage newGame(kMsgNewGame);
		turn_card(pairs, 0);
		turn_card(pairs, 1);
		send_to_window(pairs, newGame);
		snooze(1500000);

		checks++;
		if (is_responsive(pairs, team))
			printf("PASS: Pairs survives \"New game\" after turning cards\n");
		else {
			printf("FAIL: Pairs died after \"New game\"\n");
			failures++;
		}
	}

	if (is_responsive(pairs, team)) {
		BMessage quit(B_QUIT_REQUESTED);
		pairs.SendMessage(&quit);
		snooze(500000);
	}
	if (is_alive(team))
		kill_team(team);

	if (failures > 0) {
		printf("%d of %d checks failed\n", failures, checks);
		return 1;
	}
	printf("all %d checks passed\n", checks);
	return 0;
}

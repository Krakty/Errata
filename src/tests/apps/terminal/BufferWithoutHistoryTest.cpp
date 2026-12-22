/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Ticket #18834: Terminal crashed in BasicTerminalBuffer::FindWord() when
	the mouse was above the view while the alternate screen (e.g. "top") was
	shown. The alternate screen has no history, and a line above the screen
	was looked up with a negative index into the screen lines.

	A buffer without history has no lines above its screen: every lookup of
	such a line must fail, and must not read outside the screen lines.
*/


#include <stdio.h>

#include "BasicTerminalBuffer.h"
#include "TerminalCharClassifier.h"
#include "TermPos.h"


static int sFailures = 0;


static void
check(bool condition, const char* what, int32 y)
{
	if (!condition) {
		printf("FAIL: %s at line %" B_PRId32 "\n", what, y);
		sFailures++;
	}
}


int
main()
{
	const int32 kWidth = 80;
	const int32 kHeight = 24;

	BasicTerminalBuffer buffer;
	if (buffer.Init(kWidth, kHeight, 0) != B_OK) {
		printf("FAIL: Init()\n");
		return 1;
	}
	if (buffer.HistorySize() != 0) {
		printf("FAIL: buffer has history\n");
		return 1;
	}

	DefaultCharClassifier classifier("");

	for (int32 y = -1; y >= -10 * kHeight; y--) {
		TermPos start;
		TermPos end;
		check(!buffer.FindWord(TermPos(0, y), &classifier, true, start, end),
			"FindWord() found a word", y);
		check(buffer.LineLength(y) == 0, "LineLength() != 0", y);

		UTF8Char character;
		Attributes attributes;
		check(buffer.GetChar(y, 0, character, attributes) == NO_CHAR,
			"GetChar() found a character", y);
	}

	// lines on the screen still work
	TermPos start;
	TermPos end;
	check(buffer.FindWord(TermPos(0, 0), &classifier, true, start, end),
		"FindWord() on an empty screen line", 0);

	if (sFailures > 0) {
		printf("%d failures\n", sFailures);
		return 1;
	}

	printf("PASS\n");
	return 0;
}

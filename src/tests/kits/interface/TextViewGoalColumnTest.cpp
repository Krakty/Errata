/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #9385: moving the caret up or down
	through an empty (or shorter) line forgot the column it started in, so
	it ended up in the first column of the next line.

	Needs a display.
*/


#include <Application.h>
#include <TextView.h>
#include <Window.h>

#include <stdio.h>


static int sFailures = 0;


static void
press(BTextView* view, char key, int times)
{
	for (int i = 0; i < times; i++)
		view->KeyDown(&key, 1);
}


static void
check(BTextView* view, const char* what, int32 expected)
{
	int32 start, end;
	view->GetSelection(&start, &end);
	if (start != expected || end != expected) {
		printf("FAIL: %s: caret at %d, expected %d\n", what, (int)start,
			(int)expected);
		sFailures++;
	} else
		printf("ok: %s: caret at %d\n", what, (int)start);
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-textview-goal-column-test");

	BWindow* window = new BWindow(BRect(100, 100, 500, 400), "goal column",
		B_TITLED_WINDOW, 0);
	BTextView* view = new BTextView(window->Bounds(), "text",
		BRect(5, 5, 395, 295), B_FOLLOW_ALL, B_WILL_DRAW);
	window->AddChild(view);
	view->SetFontAndColor(be_fixed_font);
	window->Show();

	window->Lock();
	view->MakeFocus(true);

	// lines start at 0, 11, 12 and 16
	view->SetText("abcdefghij\n\nabc\nabcdefghij");

	view->Select(7, 7);
	press(view, B_DOWN_ARROW, 1);
	check(view, "down onto the empty line", 11);
	press(view, B_DOWN_ARROW, 1);
	check(view, "down past the empty line, onto the short one", 15);

	view->Select(7, 7);
	press(view, B_DOWN_ARROW, 3);
	check(view, "down past the empty and the short line keeps column 7",
		23);
	press(view, B_UP_ARROW, 3);
	check(view, "and back up", 7);

	// a horizontal move starts a new column
	view->Select(23, 23);
	press(view, B_LEFT_ARROW, 2);
	press(view, B_UP_ARROW, 3);
	check(view, "up after moving left", 5);

	// an edit at the same caret offset starts a new column, too
	view->Select(7, 7);
	press(view, B_DOWN_ARROW, 1);
	view->SetText("abcdefghij\n\nabcdefghij");
	view->Select(11, 11);
	press(view, B_DOWN_ARROW, 1);
	check(view, "down after the text changed", 12);

	window->Unlock();

	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

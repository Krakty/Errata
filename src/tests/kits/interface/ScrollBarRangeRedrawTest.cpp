/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #6873: when SetRange() disabled a
	scroll bar (the content shrank to fit), only the thumb was redrawn and
	the arrows still looked enabled. SetProportion() redraws everything when
	the enabled state flips; SetRange() didn't.

	Records what a scroll bar redraws after SetRange() disables and enables
	it, and checks that both arrows are part of it.
*/


#include <Application.h>
#include <ScrollBar.h>
#include <Window.h>

#include <stdio.h>


class RecordingScrollBar : public BScrollBar {
public:
	RecordingScrollBar(BRect frame)
		:
		BScrollBar(frame, "scrollbar", NULL, 0, 100, B_VERTICAL)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		fDrawn = fDrawn.IsValid() ? fDrawn | updateRect : updateRect;
		BScrollBar::Draw(updateRect);
	}

	BRect fDrawn;
};


static int
check(BWindow* window, RecordingScrollBar* scrollBar, float min, float max,
	const char* what)
{
	window->Lock();
	scrollBar->fDrawn = BRect();
	scrollBar->SetRange(min, max);
	window->Unlock();

	snooze(1500000);

	window->Lock();
	BRect drawn = scrollBar->fDrawn;
	BRect bounds = scrollBar->Bounds();
	window->Unlock();

	float arrow = bounds.Width();
	bool ok = drawn.IsValid() && drawn.top <= bounds.top + arrow / 2
		&& drawn.bottom >= bounds.bottom - arrow / 2;
	printf("%s: %s: redrew %g to %g of %g to %g\n", ok ? "ok" : "FAIL", what,
		drawn.IsValid() ? drawn.top : -1, drawn.IsValid() ? drawn.bottom : -1,
		bounds.top, bounds.bottom);
	return ok ? 0 : 1;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-scrollbar-range-test");

	BWindow* window = new BWindow(BRect(100, 100, 300, 400), "scroll",
		B_TITLED_WINDOW, 0);
	RecordingScrollBar* scrollBar = new RecordingScrollBar(
		BRect(0, 0, B_V_SCROLL_BAR_WIDTH, 280));
	window->AddChild(scrollBar);
	window->Lock();
	scrollBar->SetProportion(0.5);
	scrollBar->SetValue(100);
		// scrolled to the end, as in the ticket
	window->Unlock();
	window->Show();
	snooze(1500000);

	int failures = 0;
	failures += check(window, scrollBar, 0, 0, "range emptied (disabled)");
	failures += check(window, scrollBar, 0, 100, "range restored (enabled)");

	window->Lock();
	window->Quit();
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

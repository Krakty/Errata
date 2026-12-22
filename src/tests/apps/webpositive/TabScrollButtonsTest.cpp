/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks the state of the tab strip's scroll buttons, and how they look.

	Ticket #20180: the "<" and ">" buttons next to the tabs scroll the tab
	strip when not all tabs fit. Each must be enabled exactly when the strip
	can scroll that way ("<" when tabs are hidden on the left, ">" when tabs
	are hidden on the right) and must look like it: an enabled button draws
	its arrow in the control text color, a disabled one dimmed. With few
	tabs ">" looked enabled, and after selecting the first of many tabs both
	looked disabled.

	Runs WebPositive in this team (see InProcessBrowser.h), opens a window,
	adds tabs, selects and scrolls them, and compares the buttons with the
	visibility of the tabs in the window's TabContainerView. It also reads
	the arrows back from the screen: the window must be on screen and not
	covered, and the mouse away from it.
*/


#include <Bitmap.h>
#include <Button.h>
#include <Screen.h>

#include <stdlib.h>

#include "InProcessBrowser.h"


static const uint32 kScrollTabsLeft = 'stlt';
static const uint32 kScrollTabsRight = 'strt';


struct StripState {
	int32	count;
	int32	selected;
	int32	firstVisible;
	int32	lastVisible;
	bool	hiddenLeft;
	bool	hiddenRight;
	bool	selectedVisible;
	bool	leftEnabled;
	bool	rightEnabled;
};


static BButton*
ScrollButton(BrowserWindow* window, uint32 what)
{
	return FindView<BButton>(window, [what](BButton* button) {
		return button->Message() != NULL && button->Message()->what == what;
	});
}


static StripState
GetState(BrowserWindow* window)
{
	StripState state = {};
	BAutolock _(window);
	// Let the window do any pending layout first, as it would before
	// drawing.
	window->UpdateIfNeeded();
	window->Layout(false);

	TabContainerView* tabs = FindView<TabContainerView>(window);
	state.count = tabs->LastTabIndex();
		// the last layout item is the filler, not a tab
	state.selected = tabs->SelectedTabIndex();
	state.firstVisible = -1;
	state.lastVisible = -1;
	for (int32 i = 0; i < state.count; i++) {
		bool visible = tabs->TabAt(i)->LayoutItem()->IsVisible();
		if (visible) {
			if (state.firstVisible < 0)
				state.firstVisible = i;
			state.lastVisible = i;
		}
		if (i == state.selected)
			state.selectedVisible = visible;
	}
	state.hiddenLeft = state.firstVisible > 0;
	state.hiddenRight = state.lastVisible >= 0
		&& state.lastVisible < state.count - 1;

	state.leftEnabled = ScrollButton(window, kScrollTabsLeft)->IsEnabled();
	state.rightEnabled = ScrollButton(window, kScrollTabsRight)->IsEnabled();
	return state;
}


/*!	Returns whether the arrow of the button is drawn in the control text
	color: some pixel of the 12 x 12 symbol in its middle is within a small
	distance of that color.
*/
static bool
ArrowInTextColor(BrowserWindow* window, uint32 what)
{
	BRect symbol;
	{
		BAutolock _(window);
		window->UpdateIfNeeded();
		BButton* button = ScrollButton(window, what);
		BRect bounds = button->Bounds();
		BPoint center((bounds.left + bounds.right) / 2,
			(bounds.top + bounds.bottom) / 2);
		symbol.Set(center.x - 6, center.y - 6, center.x + 6, center.y + 6);
		symbol = button->ConvertToScreen(symbol);
	}

	BBitmap* bitmap = NULL;
	if (BScreen(window).GetBitmap(&bitmap, false, &symbol) != B_OK
		|| bitmap == NULL) {
		CHECK(false, "reading the screen");
		return false;
	}

	rgb_color text = ui_color(B_CONTROL_TEXT_COLOR);
	bool found = false;
	int32 width = bitmap->Bounds().IntegerWidth() + 1;
	int32 height = bitmap->Bounds().IntegerHeight() + 1;
	for (int32 y = 0; y < height && !found; y++) {
		const uint8* row = (const uint8*)bitmap->Bits()
			+ y * bitmap->BytesPerRow();
		for (int32 x = 0; x < width; x++) {
			// B_RGB32: blue, green, red, alpha
			const uint8* pixel = row + x * 4;
			if (abs(pixel[2] - text.red) <= 24
				&& abs(pixel[1] - text.green) <= 24
				&& abs(pixel[0] - text.blue) <= 24) {
				found = true;
				break;
			}
		}
	}
	delete bitmap;
	return found;
}


static void
CheckState(BrowserWindow* window, const char* situation,
	bool checkSelected = true)
{
	// Give the window time to process the change and its layout.
	snooze(500000);
	StripState state = GetState(window);
	CHECK(state.leftEnabled == state.hiddenLeft
			&& state.rightEnabled == state.hiddenRight,
		"%s: %" B_PRId32 " tabs, tabs %" B_PRId32 "-%" B_PRId32 " shown, "
		"\"<\" %s (expected %s), \">\" %s (expected %s)", situation,
		state.count, state.firstVisible, state.lastVisible,
		state.leftEnabled ? "enabled" : "disabled",
		state.hiddenLeft ? "enabled" : "disabled",
		state.rightEnabled ? "enabled" : "disabled",
		state.hiddenRight ? "enabled" : "disabled");
	bool leftDark = ArrowInTextColor(window, kScrollTabsLeft);
	bool rightDark = ArrowInTextColor(window, kScrollTabsRight);
	CHECK(leftDark == state.leftEnabled && rightDark == state.rightEnabled,
		"%s: \"<\" looks %s, \">\" looks %s", situation,
		leftDark ? "enabled" : "disabled",
		rightDark ? "enabled" : "disabled");

	if (checkSelected && state.selected >= 0) {
		CHECK(state.selectedVisible, "%s: the selected tab %" B_PRId32
			" is shown", situation, state.selected);
	}
}


static void
SelectTab(BrowserWindow* window, int32 index)
{
	// What clicking a tab, the tab menu or Command-<n> does.
	BAutolock _(window);
	FindView<TabContainerView>(window)->SelectTab(index);
}


static void
Scroll(BrowserWindow* window, uint32 what)
{
	BAutolock _(window);
	ScrollButton(window, what)->Invoke();
}


static void
Test()
{
	BrowserWindow* window = OpenBrowserWindow("about:blank");
	if (window == NULL)
		return;
	{
		// Make the window narrow, so that few tabs fit.
		BAutolock _(window);
		window->ResizeTo(600, 400);
		window->Activate();
	}

	char situation[128];
	for (int32 count = 2; count <= 12; count++) {
		OpenTab(window, "about:blank", true);
		snprintf(situation, sizeof(situation),
			"tab %" B_PRId32 " of %" B_PRId32 " added and selected", count,
			count);
		CheckState(window, situation);
	}

	SelectTab(window, 0);
	CheckState(window, "first tab selected");

	Scroll(window, kScrollTabsRight);
	CheckState(window, "after \">\"", false);
	Scroll(window, kScrollTabsRight);
	CheckState(window, "after \">\" twice", false);
	Scroll(window, kScrollTabsLeft);
	CheckState(window, "after \"<\"", false);

	SelectTab(window, 11);
	CheckState(window, "last tab selected");

	SelectTab(window, 5);
	CheckState(window, "tab 6 selected");

	{
		BAutolock _(window);
		window->ResizeTo(1200, 400);
	}
	CheckState(window, "window widened");
	{
		BAutolock _(window);
		window->ResizeTo(600, 400);
	}
	CheckState(window, "window narrowed again");
}


int
main()
{
	return RunInProcessBrowserTest(&Test);
}

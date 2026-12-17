/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #18740: views added to a nested layout
	of a BCardLayout card that is not the visible one were shown anyway.
	BLayout::AddItem() only looked at the visibility of the layout's
	ancestors, not at whether the layout itself was hidden.
*/


#include <Application.h>
#include <CardLayout.h>
#include <LayoutBuilder.h>
#include <StringView.h>
#include <Window.h>

#include <stdio.h>


static int sFailures = 0;


static void
check(const char* what, BView* view, bool hidden)
{
	if (view->IsHidden() != hidden) {
		printf("FAIL: %s is %s\n", what, view->IsHidden() ? "hidden" : "shown");
		sFailures++;
	} else
		printf("ok: %s is %s\n", what, hidden ? "hidden" : "shown");
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-card-layout-test");

	BWindow* window = new BWindow(BRect(50, 50, 350, 250), "cards",
		B_TITLED_WINDOW, B_AUTO_UPDATE_SIZE_LIMITS | B_QUIT_ON_WINDOW_CLOSE);
	BCardLayout* cards = new BCardLayout();
	window->SetLayout(cards);

	BStringView* page1 = new BStringView("page 1", "Page 1");
	BStringView* page2 = new BStringView("page 2", "Page 2");
	BStringView* page3 = new BStringView("page 3", "Page 3");

	BLayoutBuilder::Cards<>(cards)
		.AddGroup(B_HORIZONTAL)
			.Add(page1)
		.End()
		.AddGroup(B_HORIZONTAL)
			.Add(page2)
		.End()
		.AddGroup(B_VERTICAL)
			.AddGroup(B_HORIZONTAL)
				.Add(page3)
			.End()
		.End()
		.SetVisibleItem((int32)0);

	window->Show();
	window->Lock();
	check("page 1 (visible card)", page1, false);
	check("page 2 (hidden card)", page2, true);
	check("page 3 (nested in a hidden card)", page3, true);

	cards->SetVisibleItem((int32)1);
	check("page 1 after switching to card 1", page1, true);
	check("page 2 after switching to card 1", page2, false);
	check("page 3 after switching to card 1", page3, true);

	cards->SetVisibleItem((int32)2);
	check("page 3 after switching to card 2", page3, false);
	window->Quit();

	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

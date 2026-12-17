/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #14849: scrolling a view with the mouse
	wheel stopped as soon as the pointer was over a BMenuField in it. A BMenu
	outside a menu window dropped the wheel message instead of passing it on
	to its parents.

	Sends a wheel message to the menu bar of a BMenuField inside a scrolled
	view and checks that the view scrolls.
*/


#include <Application.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <ScrollView.h>
#include <Window.h>

#include <stdio.h>


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-menu-wheel-scroll-test");

	BWindow* window = new BWindow(BRect(100, 100, 400, 300), "wheel",
		B_TITLED_WINDOW, 0);
	BView* target = new BView(BRect(0, 0, 280, 2000), "target", B_FOLLOW_NONE,
		B_WILL_DRAW);
	BMenu* menu = new BMenu("choices");
	menu->AddItem(new BMenuItem("one", NULL));
	menu->AddItem(new BMenuItem("two", NULL));
	BMenuField* field = new BMenuField(BRect(10, 10, 200, 30), "field",
		"Field:", menu);
	target->AddChild(field);
	BScrollView* scrollView = new BScrollView("scroll", target, B_FOLLOW_ALL,
		0, false, true);
	scrollView->ResizeTo(window->Bounds().Width(), window->Bounds().Height());
	window->AddChild(scrollView);
	window->Show();

	window->Lock();
	BScrollBar* scrollBar = scrollView->ScrollBar(B_VERTICAL);
	scrollBar->SetRange(0, 1800);
	float before = target->Bounds().top;
	BHandler* menuBar = field->MenuBar();
	window->Unlock();

	BMessage wheel(B_MOUSE_WHEEL_CHANGED);
	wheel.AddInt64("when", system_time());
	wheel.AddFloat("be:wheel_delta_x", 0.0f);
	wheel.AddFloat("be:wheel_delta_y", 3.0f);
	window->PostMessage(&wheel, menuBar);

	snooze(500000);
	window->Lock();
	float after = target->Bounds().top;
	window->Quit();

	bool ok = after > before;
	printf("%s: view top %g before, %g after the wheel over the menu field\n",
		ok ? "PASS" : "FAIL", before, after);
	return ok ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #16004: BWindowStack kept the app_server
	link of the window it was created for. Once that window quit, the next
	call used the freed link and crashed (Koder, opening and closing tabs
	quickly).

	Creates a stack from window A, adds B, quits A and keeps using the
	stack. Run with the guarded heap (LD_PRELOAD=libroot_debug.so
	MALLOC_DEBUG=g) to catch the use after free reliably: the calls must
	fail cleanly instead.
*/


#include <Application.h>
#include <Window.h>

#include <WindowStack.h>

#include <stdio.h>
#include <string.h>


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-window-stack-quit-test");

	BWindow* a = new BWindow(BRect(100, 100, 300, 200), "A", B_TITLED_WINDOW,
		0);
	BWindow* b = new BWindow(BRect(100, 100, 300, 200), "B", B_TITLED_WINDOW,
		0);
	BWindow* c = new BWindow(BRect(100, 100, 300, 200), "C", B_TITLED_WINDOW,
		0);
	a->Show();
	b->Show();
	c->Show();
	snooze(300000);

	int failures = 0;

	BWindowStack stack(a);
	status_t status = stack.AddWindow(b);
	printf("%s: AddWindow(B) while A exists: %s\n",
		status == B_OK ? "ok" : "FAIL", strerror(status));
	if (status != B_OK)
		failures++;

	a->Lock();
	a->Quit();
	snooze(300000);

	// A is gone: these must fail, not use A's freed link
	status = stack.AddWindow(c);
	printf("%s: AddWindow(C) after A quit: %s\n",
		status != B_OK ? "ok" : "FAIL", strerror(status));
	if (status == B_OK)
		failures++;

	int32 count = stack.CountWindows();
	printf("%s: CountWindows() after A quit: %d\n", count < 0 ? "ok" : "FAIL",
		(int)count);
	if (count >= 0)
		failures++;

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

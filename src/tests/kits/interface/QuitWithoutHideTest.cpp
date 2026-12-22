/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #9298: BWindow::Quit() called Hide()
	until the window was hidden. A BeOS application (3DStarchart) whose
	window overrides Hide() without calling BWindow::Hide() never got its
	window hidden, so Quit() spun forever and the application hung.

	Quits a window whose Hide() does nothing, and checks that its thread
	ends.
*/


#include <Application.h>
#include <Window.h>

#include <stdio.h>
#include <unistd.h>


class StubbornWindow : public BWindow {
public:
	StubbornWindow()
		:
		BWindow(BRect(100, 100, 300, 200), "stubborn", B_TITLED_WINDOW, 0),
		fHideCalls(0)
	{
	}

	virtual void Hide()
	{
		// doesn't call BWindow::Hide()
		fHideCalls++;
	}

	int32 fHideCalls;
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-quit-without-hide-test");

	StubbornWindow* window = new StubbornWindow();
	window->Show();
	snooze(500000);

	thread_id thread = window->Thread();
	window->PostMessage(B_QUIT_REQUESTED);

	status_t result;
	status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 3000000,
		&result);
	bool ok = status == B_OK;
	printf("%s: the window thread %s\n", ok ? "PASS" : "FAIL",
		ok ? "ended" : "is still running 3 s after B_QUIT_REQUESTED");
	if (!ok) {
		// the spinning window holds its lock: the BApplication can't be
		// deleted normally
		_exit(1);
	}
	return 0;
}

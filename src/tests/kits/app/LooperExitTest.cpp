/*
 * Copyright 2026, RenkuOS. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Loopers must stay usable while a team exits.

	exit() runs the static destructors before the image fini functions and
	before the other threads are killed. Loopers in other threads keep
	locking and unlocking in that time (an application thread a program did
	not quit, like SDL's when a program returns from main() without
	SDL_Quit()), and fini functions may still use loopers (libusb-compat
	calls libusb_exit(), which stops a BLooper, Haiku #19171). libbe's
	looper list used to be a static object, destroyed by exit(): its
	IsLooperValid() then read freed memory, so BLooper::Lock() failed and
	BLooper::Unlock() called the debugger ("looper must be locked before
	proceeding").

	This test starts a looper, returns from main(), and from a fini function
	(after the static destructors) reuses freed heap memory, then locks,
	unlocks and quits the looper. Exit status 0 means the looper list was
	still intact; status 1 means Lock() failed.
*/


#include <Looper.h>
#include <OS.h>

#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static BLooper* sLooper;


static void
say(const char* text)
{
	// stdio may already be shut down in a fini function
	write(STDOUT_FILENO, text, strlen(text));
}


static void __attribute__((destructor))
use_looper_after_static_destructors()
{
	if (sLooper == NULL)
		return;

	// Reuse the memory the static destructors freed, so that a destroyed
	// looper list cannot accidentally still look valid.
	for (int i = 0; i < 4096; i++) {
		size_t size = 8 + (i % 32) * 8;
		void* block = malloc(size);
		if (block != NULL)
			memset(block, 0xa5, size);
	}

	if (!sLooper->Lock()) {
		say("FAIL: BLooper::Lock() failed after the static destructors\n");
		_exit(1);
	}
	sLooper->Quit();
	say("PASS: looper usable after the static destructors\n");
}


int
main()
{
	sLooper = new BLooper("exit test looper");
	sLooper->Run();

	// a few more loopers, so the list has been reallocated
	for (int i = 0; i < 20; i++)
		(new BLooper("filler"))->Run();

	return 0;
}

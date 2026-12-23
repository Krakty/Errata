// SPDX-License-Identifier: MIT
// winloop: opens, moves, minimizes, restores and closes a window in a loop,
// with contents that are easy to find in a screen capture. Logs each step
// with its system_time() to stdout.
//
// usage: winloop [cycles] [x y]; a negative count holds one window for
// that many seconds.

#include <Application.h>
#include <Font.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <stdlib.h>


static const rgb_color kMagenta = {255, 0, 255, 255};
static const rgb_color kBlack = {0, 0, 0, 255};


class PatternView : public BView {
public:
	PatternView(BRect frame, int number)
		:
		BView(frame, "pattern", B_FOLLOW_ALL, B_WILL_DRAW),
		fNumber(number)
	{
	}

	virtual void Draw(BRect update)
	{
		BRect bounds = Bounds();
		SetHighColor(kMagenta);
		FillRect(bounds);
		SetHighColor(kBlack);
		for (float y = 10; y < bounds.bottom; y += 20)
			FillRect(BRect(bounds.left, y, bounds.right, y + 3));
		BFont font(be_bold_font);
		font.SetSize(72);
		SetFont(&font);
		char text[16];
		snprintf(text, sizeof(text), "%d", fNumber);
		SetHighColor(255, 255, 255);
		DrawString(text, BPoint(bounds.Width() / 2 - 40,
			bounds.Height() / 2 + 30));
	}

private:
	int fNumber;
};


static void
log_event(const char* what, int n)
{
	printf("%lld %s %d\n", (long long)system_time(), what, n);
	fflush(stdout);
}


static int32
run_loop(void* data)
{
	int cycles = ((int*)data)[0];
	int x = ((int*)data)[1];
	int y = ((int*)data)[2];

	snooze(1000000);
	if (cycles < 0) {
		// hold: one window that stays for -cycles seconds, to be dragged
		BRect frame(x, y, x + 399, y + 299);
		BWindow* window = new BWindow(frame, "winloop", B_TITLED_WINDOW,
			B_ASYNCHRONOUS_CONTROLS | B_NOT_ZOOMABLE);
		window->AddChild(new PatternView(window->Bounds(), 0));
		log_event("show", 0);
		window->Show();
		snooze(-cycles * 1000000LL);
		if (window->LockLooper())
			window->Quit();
		log_event("done", 0);
		be_app->PostMessage(B_QUIT_REQUESTED);
		return 0;
	}
	for (int n = 1; n <= cycles; n++) {
		BRect frame(x, y, x + 399, y + 299);
		BWindow* window = new BWindow(frame, "winloop", B_TITLED_WINDOW,
			B_ASYNCHRONOUS_CONTROLS | B_NOT_ZOOMABLE);
		window->AddChild(new PatternView(window->Bounds(), n));
		log_event("show", n);
		window->Show();
		snooze(700000);

		for (int step = 1; step <= 20; step++) {
			if (window->LockLooper()) {
				window->MoveBy(15, 5);
				window->UnlockLooper();
			}
			snooze(16667);
		}
		log_event("moved", n);
		snooze(500000);

		log_event("minimize", n);
		if (window->LockLooper()) {
			window->Minimize(true);
			window->UnlockLooper();
		}
		snooze(700000);
		log_event("restore", n);
		if (window->LockLooper()) {
			window->Minimize(false);
			window->UnlockLooper();
		}
		snooze(700000);

		log_event("close", n);
		if (window->LockLooper())
			window->Quit();
		snooze(700000);
	}
	log_event("done", cycles);
	be_app->PostMessage(B_QUIT_REQUESTED);
	return 0;
}


int
main(int argc, char** argv)
{
	static int args[3] = {5, 200, 150};
	if (argc > 1)
		args[0] = atoi(argv[1]);
	if (argc > 3) {
		args[1] = atoi(argv[2]);
		args[2] = atoi(argv[3]);
	}

	BApplication app("application/x-vnd.renkuos-winloop");
	thread_id thread = spawn_thread(run_loop, "loop", B_NORMAL_PRIORITY,
		args);
	resume_thread(thread);
	app.Run();
	return 0;
}

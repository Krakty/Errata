/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #19260: a window with thousands of
	views froze on its first update. The app_server's reply to
	AS_BEGIN_UPDATE lists every dirty view, and when the list outgrew the
	64 KiB link buffer the reply was never sent, so the window thread
	waited for it forever.

	Shows a window with 6400 small views, then checks that the window
	thread still answers messages, and that the views were drawn.
*/


#include <Application.h>
#include <Messenger.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>


static const int kViewsPerRow = 80;
static const float kViewSize = 5;

static int32 sDrawn = 0;


class SmallView : public BView {
public:
	SmallView(BRect frame)
		:
		BView(frame, NULL, B_FOLLOW_NONE, B_WILL_DRAW)
	{
	}

	virtual void Draw(BRect updateRect)
	{
		atomic_add(&sDrawn, 1);
		FillRect(Bounds());
	}
};


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-many-views-update-test");

	float size = kViewsPerRow * kViewSize;
	BWindow* window = new BWindow(BRect(50, 50, 50 + size - 1, 50 + size - 1),
		"many views", B_TITLED_WINDOW, 0);
	for (int y = 0; y < kViewsPerRow; y++) {
		for (int x = 0; x < kViewsPerRow; x++) {
			BRect frame(0, 0, kViewSize - 1, kViewSize - 1);
			frame.OffsetTo(x * kViewSize, y * kViewSize);
			window->AddChild(new SmallView(frame));
		}
	}
	window->Show();
	snooze(3000000);

	BMessenger messenger(window);
	BMessage ping(B_GET_PROPERTY);
	ping.AddSpecifier("Title");
	BMessage reply;
	status_t status = messenger.SendMessage(&ping, &reply, 5000000, 5000000);

	int32 drawn = atomic_get(&sDrawn);
	bool ok = status == B_OK && drawn >= kViewsPerRow * kViewsPerRow;
	printf("%s: window %s, %d of %d views drawn\n", ok ? "PASS" : "FAIL",
		status == B_OK ? "answers" : "does not answer (stuck in an update)",
		(int)drawn, kViewsPerRow * kViewsPerRow);

	if (status == B_OK && window->Lock())
		window->Quit();
	return ok ? 0 : 1;
}

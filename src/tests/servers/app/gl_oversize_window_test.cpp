/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	An OpenGL window that is larger than the screen.

	With the GPU compositor, Mesa hands the frames of a GL window to the
	app_server as GPU surfaces. The compositor has no texture for a window
	that is wider or higher than the screen. It accepted the surfaces of
	such a window all the same and cancelled each one afterwards, which the
	client takes for "the window is gone": nothing was shown in the frame's
	place, and the window was not updated as long as it was that large.

	Opens a GL window and fills it with one color per step: at 400 x 300
	pixels, wider than the screen, higher than the screen, and at 400 x 300
	again. After two seconds of frames in a step's color, a screenshot has
	to show that color in the part of the window that is on screen.

	Passes without a GPU as well (the frames are copied then); it prints
	the renderer.
*/


#include <Application.h>
#include <Bitmap.h>
#include <GLView.h>
#include <OS.h>
#include <Screen.h>
#include <Window.h>

#include <GL/gl.h>

#include <stdio.h>
#include <stdlib.h>


static BWindow* sWindow;
static BGLView* sView;
static int sFailures;


static void
draw_for(bigtime_t duration, float red, float green, float blue)
{
	bigtime_t end = system_time() + duration;
	int frames = 0;
	while (system_time() < end) {
		sView->LockGL();
		glViewport(0, 0, 4096, 4096);
		glClearColor(red, green, blue, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		sView->SwapBuffers();
		sView->UnlockGL();
		frames++;
		snooze(10000);
	}
	printf("  %d frames\n", frames);
}


static void
step(const char* what, BRect frame, float red, float green, float blue)
{
	if (sWindow->Lock()) {
		sWindow->MoveTo(frame.LeftTop());
		sWindow->ResizeTo(frame.Width(), frame.Height());
		sWindow->Unlock();
	}
	printf("%s: window %g x %g\n", what, frame.Width() + 1,
		frame.Height() + 1);
	snooze(500000);
	draw_for(2500000, red, green, blue);

	BBitmap* screenshot = NULL;
	BScreen screen(sWindow);
	if (screen.GetBitmap(&screenshot, false) != B_OK || screenshot == NULL) {
		printf("  FAIL: no screenshot\n");
		sFailures++;
		return;
	}
	// a point of the view that is on screen in every step
	BPoint point(frame.left + 60, frame.top + 60);
	uint8* pixel = (uint8*)screenshot->Bits()
		+ (int32)point.y * screenshot->BytesPerRow() + (int32)point.x * 4;
	bool ok = abs(pixel[2] - (int)(red * 255)) < 24
		&& abs(pixel[1] - (int)(green * 255)) < 24
		&& abs(pixel[0] - (int)(blue * 255)) < 24;
	printf("  %s: the screen shows %d %d %d at %g, %g, the frames are "
		"%d %d %d\n", ok ? "ok" : "FAIL", pixel[2], pixel[1], pixel[0],
		point.x, point.y, (int)(red * 255), (int)(green * 255),
		(int)(blue * 255));
	if (!ok)
		sFailures++;
	delete screenshot;
}


static status_t
test_thread(void*)
{
	snooze(1000000);
	sView->LockGL();
	printf("GL_RENDERER = %s\n", glGetString(GL_RENDERER));
	sView->UnlockGL();

	BRect screen = BScreen().Frame();
	step("smaller than the screen", BRect(100, 100, 499, 399), 1, 0, 0);
	step("wider than the screen",
		BRect(40, 100, 40 + screen.Width() + 120, 399), 0, 1, 0);
	step("higher than the screen",
		BRect(100, 40, 499, 40 + screen.Height() + 120), 0, 0, 1);
	step("smaller than the screen again", BRect(100, 100, 499, 399), 1, 1,
		0);

	printf(sFailures == 0 ? "PASS\n" : "FAIL: %d steps were not shown\n",
		sFailures);
	fflush(stdout);
	exit(sFailures == 0 ? 0 : 1);
	return 0;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.Errata-gl-oversize-window-test");

	sWindow = new BWindow(BRect(100, 100, 499, 399), "GL oversize",
		B_TITLED_WINDOW, B_QUIT_ON_WINDOW_CLOSE);
	sView = new BGLView(sWindow->Bounds(), "gl", B_FOLLOW_ALL, B_WILL_DRAW,
		BGL_RGB | BGL_DOUBLE);
	sWindow->AddChild(sView);
	sWindow->Show();

	resume_thread(spawn_thread(test_thread, "test", B_NORMAL_PRIORITY, NULL));
	app.Run();
	return 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #14458: BWindow::Zoom() came out one
	pixel smaller than the zoom limits whenever the free space around the
	limits was odd, because it inset both sides by the rounded half.

	For a range of zoom limits smaller than the screen, checks the size
	that Zoom() hands to the Zoom(BPoint, float, float) hook.
*/


#include <Application.h>
#include <Screen.h>
#include <Window.h>

#include <stdio.h>


class ZoomWindow : public BWindow {
public:
	ZoomWindow()
		:
		BWindow(BRect(100, 100, 200, 200), "zoom", B_TITLED_WINDOW, 0),
		fWidth(-1),
		fHeight(-1)
	{
	}

	using BWindow::Zoom;

	virtual void Zoom(BPoint origin, float width, float height)
	{
		// record only; don't resize, so that every Zoom() zooms in
		fWidth = width;
		fHeight = height;
	}

	float fWidth;
	float fHeight;
};


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-zoom-limits-test");

	ZoomWindow* window = new ZoomWindow();
	window->Show();

	int failures = 0;
	for (int size = 300; size < 312; size++) {
		window->Lock();
		window->SetZoomLimits(size, size);
		window->fWidth = window->fHeight = -1;
		window->Zoom();
		float width = window->fWidth;
		float height = window->fHeight;
		window->Unlock();

		if (width != size || height != size) {
			printf("FAIL: limits %d x %d, zoomed to %g x %g\n", size, size,
				width, height);
			failures++;
		} else
			printf("ok: limits %d x %d\n", size, size);
	}

	window->Lock();
	window->Quit();
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

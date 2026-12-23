/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A view bitmap that is tiled is drawn by the app_server itself, in loops
	that step by the size of the destination rectangle. With a destination
	that is one unit "negative" the step was zero, with an inverted one it
	went the wrong way, and with coordinates too large for a float to hold
	the step was lost: the server then looped forever with the desktop
	locked, and every program's windows froze.

	Sets such destinations with each tiling flag and has the view redrawn.
	The server must draw nothing for them and go on; a proper tiled bitmap
	must still be drawn afterwards.
*/


#include "ValidationTest.h"

#include <math.h>


static bool
redraw(BView* view)
{
	if (!static_cast<ValidationView*>(view)->Redraw()) {
		printf("the view was not redrawn\n");
		return false;
	}
	return true;
}


static bool
view_bitmap_case(BWindow* window, BView* view)
{
	BBitmap bitmap(BRect(0, 0, 7, 7), B_RGB32);
	uint32* bits = (uint32*)bitmap.Bits();
	for (int32 i = 0; i < 8 * 8; i++)
		bits[i] = 0xff0000ff;
			// blue

	const float nan = nanf("");
	const float inf = HUGE_VALF;
	const BRect kDestinations[] = {
		BRect(0, 10, 10, 9),		// step 0
		BRect(10, 0, 9, 10),
		BRect(10, 10, 9, 9),
		BRect(0, 10, 10, 5),		// steps away
		BRect(10, 0, 5, 10),
		BRect(0, 300, 10, 299),		// below and right of the view
		BRect(400, 0, 399, 10),
		BRect(1e9, 1e9, 1e9 + 1, 1e9 + 1),	// step lost in the float
		BRect(2e9, 2e9, 2e9, 2e9),
		BRect(-1e9, -1e9, -1e9 + 7, -1e9 + 7),	// 10^8 tiles away
		BRect(-2147483648.0f, -2147483648.0f, 2147483648.0f, 2147483648.0f),
		BRect(nan, nan, nan, nan),
		BRect(0, 0, inf, inf),
		BRect(-inf, -inf, inf, inf),
		BRect(inf, inf, -inf, -inf)
	};
	const uint32 kOptions[] = { B_TILE_BITMAP_Y, B_TILE_BITMAP_X,
		B_TILE_BITMAP, 0 };

	for (size_t i = 0; i < sizeof(kDestinations) / sizeof(BRect); i++) {
		for (size_t j = 0; j < sizeof(kOptions) / sizeof(uint32); j++) {
			view->SetViewBitmap(&bitmap, bitmap.Bounds(), kDestinations[i],
				B_FOLLOW_NONE, kOptions[j]);
			if (!redraw(view))
				return false;
		}
	}

	// the same through a scale that turns a proper rectangle over
	view->SetViewBitmap(&bitmap, bitmap.Bounds(), BRect(0, 0, 7, 7),
		B_FOLLOW_NONE, B_TILE_BITMAP);
	view->SetScale(-1);
	if (!redraw(view))
		return false;
	view->SetScale(1);

	// a proper tiled bitmap covers the view
	if (!redraw(view))
		return false;
	rgb_color color = view_pixel(view, BPoint(100, 100));
	view->ClearViewBitmap();
	if (color.red != 0 || color.green != 0 || color.blue != 255) {
		printf("the tiled view bitmap was not drawn: %d %d %d\n", color.red,
			color.green, color.blue);
		return false;
	}

	// and an empty destination draws nothing: the view color shows
	view->SetViewBitmap(&bitmap, bitmap.Bounds(), BRect(0, 10, 10, 9),
		B_FOLLOW_NONE, B_TILE_BITMAP);
	if (!redraw(view))
		return false;
	color = view_pixel(view, BPoint(100, 100));
	view->ClearViewBitmap();
	if (color.red != 255 || color.green != 255 || color.blue != 255) {
		printf("an empty destination drew something: %d %d %d\n", color.red,
			color.green, color.blue);
		return false;
	}

	return true;
}


int
main()
{
	return run_validation_test("view_bitmap_tile_test", view_bitmap_case,
		120000000);
}

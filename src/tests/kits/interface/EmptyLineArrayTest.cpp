/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #10598: BeOS applications (the Sphere
	screen saver) call BeginLineArray(0) when they have no lines to draw.
	BeOS accepted that; Haiku dropped into the debugger.

	Draws an empty line array (and a negative count, plus AddLine() calls
	into it) into an offscreen bitmap and then a normal one, and checks
	that only the normal one drew anything.
*/


#include <Application.h>
#include <Bitmap.h>
#include <View.h>

#include <stdio.h>


static const rgb_color kWhite = { 255, 255, 255, 255 };
static const rgb_color kBlack = { 0, 0, 0, 255 };


static int
count_black(BBitmap& bitmap)
{
	int black = 0;
	const uint8* bits = (const uint8*)bitmap.Bits();
	for (int32 y = 0; y < 32; y++) {
		const uint8* row = bits + y * bitmap.BytesPerRow();
		for (int32 x = 0; x < 32; x++) {
			if (row[x * 4] == 0 && row[x * 4 + 1] == 0 && row[x * 4 + 2] == 0)
				black++;
		}
	}
	return black;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-empty-line-array-test");

	BBitmap bitmap(BRect(0, 0, 31, 31), B_RGB32, true);
	BView* view = new BView(bitmap.Bounds(), "view", 0, 0);
	bitmap.AddChild(view);
	bitmap.Lock();

	view->SetHighColor(kWhite);
	view->FillRect(view->Bounds());

	view->BeginLineArray(0);
	view->EndLineArray();

	view->BeginLineArray(-3);
	view->AddLine(BPoint(0, 0), BPoint(31, 31), kBlack);
	view->EndLineArray();

	view->Sync();
	int emptyBlack = count_black(bitmap);

	view->BeginLineArray(1);
	view->AddLine(BPoint(0, 5), BPoint(31, 5), kBlack);
	view->EndLineArray();
	view->Sync();
	int lineBlack = count_black(bitmap);

	bitmap.Unlock();

	bool ok = emptyBlack == 0 && lineBlack == 32;
	printf("%s: empty arrays drew %d pixels, a one line array %d (expected "
		"0 and 32)\n", ok ? "PASS" : "FAIL", emptyBlack, lineBlack);
	return ok ? 0 : 1;
}

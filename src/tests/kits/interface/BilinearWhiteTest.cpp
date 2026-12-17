/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #17157: bilinear scaling darkened
	bitmaps. The filter weights add up to 255 but the sums were divided by
	256, so white came out as 253.

	Scales a uniform bitmap with B_FILTER_BITMAP_BILINEAR into an offscreen
	bitmap, for several scale factors, colours and colour spaces, and checks
	that every pixel keeps its colour (within 1).
*/


#include <Application.h>
#include <Bitmap.h>
#include <View.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static int
check(color_space space, uint8 value, float scale)
{
	BBitmap source(BRect(0, 0, 63, 63), space);
	uint8* bits = (uint8*)source.Bits();
	for (int32 i = 0; i < source.BitsLength(); i += 4) {
		bits[i] = bits[i + 1] = bits[i + 2] = value;
		bits[i + 3] = 255;
	}

	int32 size = (int32)(64 * scale);
	BBitmap target(BRect(0, 0, size - 1, size - 1), B_RGB32, true);
	BView* view = new BView(target.Bounds(), "view", 0, 0);
	target.AddChild(view);
	target.Lock();
	view->SetHighColor(0, 0, 255);
	view->FillRect(view->Bounds());
	view->SetDrawingMode(B_OP_COPY);
	view->DrawBitmap(&source, source.Bounds(), view->Bounds(),
		B_FILTER_BITMAP_BILINEAR);
	view->Sync();
	target.Unlock();

	int worst = 0;
	const uint8* result = (const uint8*)target.Bits();
	for (int32 y = 0; y < size; y++) {
		const uint8* row = result + y * target.BytesPerRow();
		for (int32 x = 0; x < size; x++) {
			for (int c = 0; c < 3; c++) {
				int diff = abs((int)row[x * 4 + c] - (int)value);
				if (diff > worst)
					worst = diff;
			}
		}
	}

	bool ok = worst <= 1;
	printf("%s: %s %u scaled %.2f: largest error %d\n", ok ? "ok" : "FAIL",
		space == B_RGB32 ? "B_RGB32" : "B_RGBA32", value, scale, worst);
	return ok ? 0 : 1;
}


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-bilinear-white-test");

	int failures = 0;
	static const float kScales[] = { 1.5f, 2.0f, 3.25f, 0.75f };
	static const uint8 kValues[] = { 255, 128 };
	for (size_t s = 0; s < sizeof(kScales) / sizeof(kScales[0]); s++) {
		for (size_t v = 0; v < sizeof(kValues); v++) {
			failures += check(B_RGB32, kValues[v], kScales[s]);
			failures += check(B_RGBA32, kValues[v], kScales[s]);
		}
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

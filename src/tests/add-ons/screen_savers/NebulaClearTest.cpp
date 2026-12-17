/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku ticket #18589: with an internal width larger than the screen, the
	Nebula screen saver left parts of the screen uncovered: it scales its
	view down to draw its picture, and cleared the screen with the view's
	frame in the scaled coordinates, which only covers part of it.

	The test loads the Nebula add-on (the given file, or the installed one),
	runs it on an offscreen 1280x800 view that is painted blue first, with
	an internal width of 1600 pixels and the 2:3.5 format, and checks that no
	blue is left on the borders of the view after the first frame.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <image.h>
#include <ScreenSaver.h>
#include <View.h>


typedef BScreenSaver* (*instantiate_func)(BMessage*, image_id);

static const rgb_color kBlue = { 51, 102, 152, 255 };


static bool
is_blue(const BBitmap& bitmap, int32 x, int32 y)
{
	const uint8* bits = (const uint8*)bitmap.Bits()
		+ y * bitmap.BytesPerRow() + x * 4;
	// B_RGB32 is stored as blue, green, red, alpha
	return bits[0] == kBlue.blue && bits[1] == kBlue.green
		&& bits[2] == kBlue.red;
}


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1]
		: "/boot/system/add-ons/Screen Savers/Nebula";

	BApplication app("application/x-vnd.RenkuOS-NebulaClearTest");

	image_id image = load_add_on(path);
	if (image < 0) {
		fprintf(stderr, "could not load %s: %s\n", path, strerror(image));
		return 2;
	}

	instantiate_func instantiate;
	if (get_image_symbol(image, "instantiate_screen_saver",
			B_SYMBOL_TYPE_TEXT, (void**)&instantiate) != B_OK) {
		fprintf(stderr, "%s is not a screen saver\n", path);
		return 2;
	}

	BMessage settings;
	settings.AddInt32("width", 1600);
	settings.AddInt8("border", 2);
		// 2:3.5, black borders above and below the picture

	BScreenSaver* saver = instantiate(&settings, image);
	if (saver == NULL || saver->InitCheck() != B_OK) {
		fprintf(stderr, "could not instantiate the screen saver\n");
		return 2;
	}

	BBitmap bitmap(BRect(0, 0, 1279, 799), B_BITMAP_ACCEPTS_VIEWS, B_RGB32);
	BView* view = new BView(bitmap.Bounds(), "saver", B_FOLLOW_NONE,
		B_WILL_DRAW);
	bitmap.AddChild(view);

	bitmap.Lock();
	view->SetHighColor(kBlue);
	view->FillRect(view->Bounds());
	view->Sync();

	saver->StartSaver(view, false);
	saver->Draw(view, 0);
	view->Sync();
	bitmap.Unlock();

	struct {
		int32 x, y;
		const char* name;
	} points[] = {
		{ 0, 0, "top left" },
		{ 1279, 0, "top right" },
		{ 0, 799, "bottom left" },
		{ 1279, 799, "bottom right" },
		{ 640, 799, "bottom middle" },
		{ 1279, 400, "right middle" },
	};

	int failures = 0;
	int count = sizeof(points) / sizeof(points[0]);
	for (int i = 0; i < count; i++) {
		if (is_blue(bitmap, points[i].x, points[i].y)) {
			printf("FAIL: the %s pixel (%" B_PRId32 ", %" B_PRId32
				") still shows what was there before\n", points[i].name,
				points[i].x, points[i].y);
			failures++;
		} else {
			printf("PASS: the %s pixel (%" B_PRId32 ", %" B_PRId32
				") is covered\n", points[i].name, points[i].x, points[i].y);
		}
	}

	int32 blueRows = 0;
	for (int32 y = 0; y < 800; y++) {
		for (int32 x = 0; x < 1280; x++) {
			if (is_blue(bitmap, x, y)) {
				blueRows++;
				break;
			}
		}
	}
	printf("rows with uncovered pixels: %" B_PRId32 " of 800\n", blueRows);

	saver->StopSaver();
	delete saver;
	unload_add_on(image);

	if (failures > 0) {
		printf("%d of %d checks failed\n", failures, count);
		return 1;
	}
	printf("all %d checks passed\n", count);
	return 0;
}

/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Cursors made from bitmaps that are not 32 bits deep, and from bitmaps
	that are not what they say.

	BCursor(const BBitmap*) sends the bitmap in its own color space, and the
	app_server kept the cursor in it. Everything that draws a cursor reads
	4 bytes per pixel, so an 8 bit cursor was read to four times its
	length: other memory of the app_server was drawn on screen (and put
	into screenshots), or the app_server crashed. The size was not checked
	against the bits sent either.

	For each color space this makes a cursor of 48 x 48 pixels, red in the
	left half and blue in the right one, puts the pointer over a window of
	its own, and reads a screenshot with the cursor: the cursor has to be
	in it as it is. Then it sends cursor bitmaps with sizes that don't fit
	the bits, which have to be refused. The app_server has to be the same
	team at the end.

	Nothing else may move the pointer while this runs. Run the app_server
	with the guarded heap (LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=g) to
	turn every read past a cursor into a crash.
*/


#include <Application.h>
#include <Bitmap.h>
#include <Cursor.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>
#include <WindowScreen.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>

#include <math.h>
#include <stdio.h>
#include <string.h>


static const int32 kSize = 48;
static int sFailures = 0;


static team_id
app_server_team()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "/servers/app_server") != NULL)
			return info.team;
	}
	return -1;
}


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf(ok ? "  ok: " : "  FAIL: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	if (!ok)
		sFailures++;
}


static void
test_color_space(BWindow* window, BView* view, color_space space,
	const char* name)
{
	printf("%s\n", name);

	// draw the two halves in 32 bits and let BBitmap convert them
	BBitmap source(BRect(0, 0, kSize - 1, kSize - 1), 0, B_RGBA32);
	if (source.InitCheck() != B_OK) {
		// (the app_server is gone, for example)
		check(false, "no bitmap: %s", strerror(source.InitCheck()));
		return;
	}
	for (int32 y = 0; y < kSize; y++) {
		uint32* row = (uint32*)((uint8*)source.Bits()
			+ y * source.BytesPerRow());
		for (int32 x = 0; x < kSize; x++)
			row[x] = x < kSize / 2 ? 0xffff0000 : 0xff0000ff;
	}
	BBitmap bitmap(source.Bounds(), 0, space);
	if (bitmap.InitCheck() != B_OK || bitmap.ImportBits(&source) != B_OK) {
		check(false, "no bitmap in this color space");
		return;
	}

	BCursor cursor(&bitmap, BPoint(0, 0));
	check(cursor.InitCheck() == B_OK, "BCursor: %s",
		strerror(cursor.InitCheck()));
	if (cursor.InitCheck() != B_OK)
		return;

	BPoint where(200, 200);
	if (window->Lock()) {
		view->SetViewCursor(&cursor, true);
		window->Unlock();
	}
	// move, so that the view under the pointer is looked up again
	set_mouse_position((int32)where.x + 30, (int32)where.y + 30);
	snooze(300000);
	set_mouse_position((int32)where.x, (int32)where.y);
	snooze(700000);

	BBitmap* screenshot = NULL;
	BScreen screen(window);
	if (screen.GetBitmap(&screenshot, true) != B_OK || screenshot == NULL) {
		check(false, "no screenshot");
		return;
	}
	int32 red = 0, blue = 0, other = 0;
	uint32 firstOther = 0;
	for (int32 y = 0; y < kSize; y++) {
		for (int32 x = 0; x < kSize; x++) {
			uint8* pixel = (uint8*)screenshot->Bits()
				+ ((int32)where.y + y) * screenshot->BytesPerRow()
				+ ((int32)where.x + x) * 4;
			// (5 bits per component come back as 248)
			if (x < kSize / 2 && pixel[2] >= 240 && pixel[1] <= 16
				&& pixel[0] <= 16) {
				red++;
			} else if (x >= kSize / 2 && pixel[0] >= 240 && pixel[1] <= 16
				&& pixel[2] <= 16) {
				blue++;
			} else if (other++ == 0)
				firstOther = *(uint32*)pixel;
		}
	}
	delete screenshot;
	check(red == kSize * kSize / 2 && blue == kSize * kSize / 2,
		"cursor in the screenshot: %" B_PRId32 " red, %" B_PRId32
		" blue, %" B_PRId32 " other pixels (first 0x%08" B_PRIx32 ")", red,
		blue, other, firstOther);

	if (window->Lock()) {
		view->SetViewCursor(B_CURSOR_SYSTEM_DEFAULT, true);
		window->Unlock();
	}
}


/*!	Sends a cursor bitmap as BCursor does, with whatever is given. */
static status_t
create_cursor(BRect bounds, BPoint hotSpot, color_space space,
	int32 bytesPerRow, int32 size)
{
	uint8* bits = new uint8[size];
	memset(bits, 0xff, size);

	BPrivate::AppServerLink link;
	link.StartMessage(AS_CREATE_CURSOR_BITMAP);
	link.Attach<BRect>(bounds);
	link.Attach<BPoint>(hotSpot);
	link.Attach<color_space>(space);
	link.Attach<int32>(bytesPerRow);
	link.Attach<int32>(size);
	link.Attach(bits, size);
	delete[] bits;

	status_t status;
	status_t error = link.FlushWithReply(status);
	if (error != B_OK)
		return error;
	if (status == B_OK) {
		int32 token;
		link.Read<int32>(&token);
		link.StartMessage(AS_DELETE_CURSOR);
		link.Attach<int32>(token);
		link.Flush();
	}
	return status;
}


static void
test_refused(const char* what, BRect bounds, BPoint hotSpot,
	color_space space, int32 bytesPerRow, int32 size, bool refused = true)
{
	status_t status = create_cursor(bounds, hotSpot, space, bytesPerRow,
		size);
	check((status != B_OK) == refused, "%s: %s", what, strerror(status));
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.Errata-cursor-bitmap-depth-test");

	team_id server = app_server_team();

	BWindow* window = new BWindow(BRect(100, 100, 499, 499), "cursor depths",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL, 0);
	BView* view = new BView(window->Bounds(), "view", B_FOLLOW_ALL,
		B_WILL_DRAW);
	view->SetViewColor(255, 255, 255);
	window->AddChild(view);
	window->Show();
	window->Activate();
	snooze(1000000);

	test_color_space(window, view, B_RGBA32, "B_RGBA32");
	test_color_space(window, view, B_RGB32, "B_RGB32");
	test_color_space(window, view, B_RGB24, "B_RGB24");
	test_color_space(window, view, B_RGB16, "B_RGB16");
	test_color_space(window, view, B_RGB15, "B_RGB15");
	test_color_space(window, view, B_RGBA15, "B_RGBA15");
	test_color_space(window, view, B_CMAP8, "B_CMAP8");

	printf("sizes that don't fit\n");
	BRect bounds(0, 0, kSize - 1, kSize - 1);
	test_refused("a bitmap as it should be", bounds, B_ORIGIN, B_RGBA32,
		kSize * 4, kSize * kSize * 4, false);
	test_refused("rows with padding", bounds, B_ORIGIN, B_CMAP8, kSize + 16,
		(kSize + 16) * kSize, false);
	test_refused("16 bytes for 48 x 48 pixels", bounds, B_ORIGIN, B_RGBA32,
		kSize * 4, 16);
	test_refused("8 bit rows for 32 bit pixels", bounds, B_ORIGIN, B_RGBA32,
		kSize, kSize * kSize);
	test_refused("0 bytes per row", bounds, B_ORIGIN, B_CMAP8, 0,
		kSize * kSize);
	test_refused("negative bytes per row", bounds, B_ORIGIN, B_CMAP8, -kSize,
		kSize * kSize);
	test_refused("an empty rectangle", BRect(0, 0, -1, -1), B_ORIGIN,
		B_RGBA32, 4, 64);
	test_refused("100000 x 100000 pixels", BRect(0, 0, 99999, 99999),
		B_ORIGIN, B_RGBA32, 400000, 4096);
	test_refused("a rectangle of NaN", BRect(NAN, NAN, NAN, NAN), B_ORIGIN,
		B_RGBA32, kSize * 4, kSize * kSize * 4);
	test_refused("no color space", bounds, B_ORIGIN, B_NO_COLOR_SPACE,
		kSize * 4, kSize * kSize * 4);
	test_refused("a hot spot of NaN (taken as 0, 0)", bounds, BPoint(NAN, NAN),
		B_RGBA32, kSize * 4, kSize * kSize * 4, false);

	snooze(1000000);
	team_id serverNow = app_server_team();
	check(server >= 0 && server == serverNow, "app_server team before %"
		B_PRId32 ", after %" B_PRId32, server, serverNow);

	printf(sFailures == 0 ? "PASS\n" : "FAIL: %d checks failed\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

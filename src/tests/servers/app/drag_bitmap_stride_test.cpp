/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A dragged bitmap whose rows are longer than its pixels need.

	BBitmap(bounds, flags, space, bytesPerRow) takes any row length that
	holds the pixels: padding is legal. The app_server combined the drag
	bitmap and the cursor into one bitmap whose rows hold only the pixels,
	and copied every row of the drag bitmap in its full length into it: it
	wrote past the end of its buffer, by the padding of the last row at
	least and by megabytes if the client wanted it.

	Opens a window covering the screen. When a mouse button is pressed in
	it, starts dragging a bitmap of 32 x 32 pixels with the row length
	given (the padding of each row is filled with green, the pixels are
	red in the left half and blue in the right one), then checks that the
	app_server is still the same team, and that a screenshot with the
	cursor shows the bitmap where it has to be, without any green.

	Needs a display and a mouse button that is held for four seconds:
	"mouse_button 1" in the QEMU monitor, or an input-send-event over QMP.
	Run the app_server with the guarded heap (LD_PRELOAD=libroot_debug.so
	MALLOC_DEBUG=g) to turn every byte written past the buffer into a
	crash; with the ordinary heap a small overrun may go unnoticed.

	usage: drag_bitmap_stride_test [ <bytes per row> [ <offset x> <offset y> ] ]
		(default: 192 bytes per row, that is 64 bytes of padding, and an
		offset of -8 -8, the bitmap to the bottom right of the pointer;
		with an offset given, only the survival of the app_server is
		checked.)
*/


#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const int32 kSize = 32;

static int32 sBytesPerRow = kSize * 4 + 64;
static BPoint sOffset(-8, -8);
static bool sCheckPicture = true;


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


class DragView : public BView {
public:
	DragView(BRect frame)
		:
		BView(frame, "drag", B_FOLLOW_ALL, B_WILL_DRAW)
	{
		SetViewColor(255, 255, 255);
	}

	virtual void MouseDown(BPoint where)
	{
		team_id server = app_server_team();

		BBitmap* bitmap = new BBitmap(BRect(0, 0, kSize - 1, kSize - 1), 0,
			B_RGBA32, sBytesPerRow);
		if (bitmap->InitCheck() != B_OK
			|| bitmap->BytesPerRow() != sBytesPerRow) {
			printf("FAIL: no bitmap with %" B_PRId32 " bytes per row: %s, %"
				B_PRId32 "\n", sBytesPerRow, strerror(bitmap->InitCheck()),
				bitmap->BytesPerRow());
			_exit(1);
		}
		for (int32 y = 0; y < kSize; y++) {
			uint32* row = (uint32*)((uint8*)bitmap->Bits()
				+ y * sBytesPerRow);
			for (int32 x = 0; x < sBytesPerRow / 4; x++) {
				row[x] = x >= kSize ? 0xff00ff00
					: x < kSize / 2 ? 0xffff0000 : 0xff0000ff;
			}
		}

		BMessage message('drag');
		DragMessage(&message, bitmap, B_OP_COPY, sOffset);

		BPoint screenWhere = ConvertToScreen(where);
		snooze(2000000);

		team_id serverNow = app_server_team();
		printf("app_server team before %" B_PRId32 ", after %" B_PRId32 "\n",
			server, serverNow);
		if (server < 0 || serverNow != server) {
			printf("FAIL: the app_server did not survive the drag\n");
			_exit(1);
		}

		if (!sCheckPicture) {
			printf("PASS\n");
			_exit(0);
		}

		BBitmap* screenshot = NULL;
		BScreen screen(Window());
		if (screen.GetBitmap(&screenshot, true) != B_OK
			|| screenshot == NULL) {
			printf("FAIL: no screenshot\n");
			_exit(1);
		}

		// The bitmap is at the pointer plus 8 in both directions. Leave
		// the top left quarter out, the cursor is drawn over it.
		int32 red = 0, blue = 0, green = 0, other = 0;
		BRect bounds = screenshot->Bounds();
		for (int32 y = 0; y < kSize; y++) {
			for (int32 x = 0; x < kSize; x++) {
				if (x < kSize / 2 && y < kSize / 2)
					continue;
				BPoint point = screenWhere + BPoint(8 + x, 8 + y);
				if (!bounds.Contains(point))
					continue;
				uint8* pixel = (uint8*)screenshot->Bits()
					+ (int32)point.y * screenshot->BytesPerRow()
					+ (int32)point.x * 4;
				bool isRed = pixel[2] > 200 && pixel[1] < 40 && pixel[0] < 40;
				bool isBlue = pixel[0] > 200 && pixel[1] < 40 && pixel[2] < 40;
				if (pixel[1] > 200 && pixel[0] < 40 && pixel[2] < 40)
					green++;
				else if (x < kSize / 2 ? isRed : isBlue)
					(isRed ? red : blue)++;
				else
					other++;
			}
		}
		delete screenshot;

		printf("of the dragged bitmap in the screenshot: %" B_PRId32
			" red and %" B_PRId32 " blue pixels in place, %" B_PRId32
			" green (padding), %" B_PRId32 " other\n", red, blue, green,
			other);
		bool ok = red == kSize * kSize / 4 && blue == kSize * kSize / 2
			&& green == 0 && other == 0;
		printf(ok ? "PASS\n" : "FAIL: the dragged bitmap is not drawn as "
			"it is\n");
		_exit(ok ? 0 : 1);
	}
};


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1)
		sBytesPerRow = strtol(argv[1], NULL, 0);
	if (argc > 3) {
		sOffset.Set(strtod(argv[2], NULL), strtod(argv[3], NULL));
		sCheckPicture = false;
	}

	BApplication app("application/x-vnd.Errata-drag-bitmap-stride-test");

	BRect frame = BScreen().Frame();
	BWindow* window = new BWindow(frame, "drag stride test",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL, 0);
	window->AddChild(new DragView(window->Bounds()));
	window->Show();
	printf("waiting for a mouse button press (%" B_PRId32 " bytes per row, "
		"offset %g %g)\n", sBytesPerRow, sOffset.x, sOffset.y);

	app.Run();
	return 1;
}

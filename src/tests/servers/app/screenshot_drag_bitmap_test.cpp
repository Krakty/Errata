/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #20310 and #6462: a screenshot with
	the cursor ("screenshot -m", BScreen::GetBitmap(..., true)) left out the
	bitmap being dragged.

	Opens a window covering the screen. When a mouse button is pressed in
	it, starts dragging a solid red bitmap, takes a screenshot with the
	cursor, and checks that the red bitmap is in it.

	Needs a display, a mouse button press and pointer movement while the
	button is held (the bitmap was only left out once it moved): drive them
	through the QEMU monitor ("mouse_button 1", a few "mouse_move 20 20",
	then "mouse_button 0") while the test runs.
*/


#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>


static int
count_red(BBitmap* screenshot, BPoint where)
{
	// count the red pixels around the pointer
	int count = 0;
	BRect bounds = screenshot->Bounds();
	uint8* bits = (uint8*)screenshot->Bits();
	int32 bpr = screenshot->BytesPerRow();
	for (int32 y = (int32)where.y - 40; y <= (int32)where.y + 40; y++) {
		for (int32 x = (int32)where.x - 40; x <= (int32)where.x + 40; x++) {
			if (!bounds.Contains(BPoint(x, y)))
				continue;
			uint8* pixel = bits + y * bpr + x * 4;
			if (pixel[2] > 200 && pixel[1] < 40 && pixel[0] < 40)
				count++;
		}
	}
	return count;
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
		BBitmap* bitmap = new BBitmap(BRect(0, 0, 31, 31), B_RGBA32);
		uint32* bits = (uint32*)bitmap->Bits();
		for (int32 i = 0; i < 32 * 32; i++)
			bits[i] = 0xffff0000;
		BMessage message('drag');
		DragMessage(&message, bitmap, B_OP_COPY, BPoint(-8, -8));
			// to the bottom right of the pointer

		BPoint screenWhere = ConvertToScreen(where);
		snooze(3000000);
			// time for the pointer to move

		BBitmap* screenshot = NULL;
		BScreen screen(Window());
		screen.GetBitmap(&screenshot, true);
		int red = screenshot != NULL
			? count_red(screenshot, screenWhere + BPoint(24, 24)) : 0;
		delete screenshot;

		printf("red pixels of the dragged bitmap in the screenshot: %d\n",
			red);
		if (red < 32 * 32 / 2)
			printf("FAIL: the dragged bitmap is not in the screenshot\n");
		else
			printf("PASS\n");
		_exit(red < 32 * 32 / 2 ? 1 : 0);
	}
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-screenshot-drag-test");

	BRect frame = BScreen().Frame();
	BWindow* window = new BWindow(frame, "drag test", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, 0);
	window->AddChild(new DragView(window->Bounds()));
	window->Show();
	printf("waiting for a mouse button press\n");

	app.Run();
	return 1;
}

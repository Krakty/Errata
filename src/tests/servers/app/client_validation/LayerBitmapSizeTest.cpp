/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The app_server sizes the bitmap of a layer from the bounding box of what
	the client draws into it. With a width of 2^30 + 1 pixels the row length
	(4 * width) overflowed 32 bits to 4 bytes: the buffer was 12 bytes, and
	the layer was then drawn into it as if it had the full size. The pixels
	in picture data (width, height, row length from the data) reached the
	same allocation.

	Draws such layers and such a picture. The server must not allocate a
	bitmap of a size it cannot draw into, and the part of a huge layer that
	lies in the view must still be drawn.
*/


#include "ValidationTest.h"

#include <PictureProtocol.h>


static bool
layer_bitmap_case(BWindow* window, BView* view)
{
	// width 2^30 + 1: 12 byte buffer
	view->BeginLayer(128);
	view->FillRect(BRect(0, 0, 1073741824, 0));
	view->EndLayer();
	view->Sync();

	// other sizes around the overflow, and both directions
	static const float kSizes[] = { 536870912.0f, 1073741823.0f, 1073741825.0f,
		2147483648.0f, 4294967296.0f };
	for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
		view->BeginLayer(128);
		view->FillRect(BRect(0, 0, kSizes[i], 2));
		view->EndLayer();
		view->BeginLayer(128);
		view->FillRect(BRect(0, 0, 2, kSizes[i]));
		view->EndLayer();
		view->BeginLayer(128);
		view->FillRect(BRect(-kSizes[i], -kSizes[i], kSizes[i], kSizes[i]));
		view->EndLayer();
		view->Sync();
	}

	// pixels in picture data: a row length that overflows, three rows of
	// four bytes in the data
	PictureData data;
	BMallocIO op;
	data.Add(op, BRect(0, 0, 99, 2));
	data.Add(op, BRect(0, 0, 99, 2));
	data.Add<uint32>(op, 0x40000001);
	data.Add<uint32>(op, 3);
	data.Add<uint32>(op, 4);
	data.Add<uint32>(op, B_RGBA32);
	data.Add<uint32>(op, 0);
	data.Add<int32>(op, 12);
	const uint8 pixels[12] = { 0 };
	op.Write(pixels, sizeof(pixels));
	data.Op(B_PIC_DRAW_PIXELS, op.Buffer(), op.BufferLength());

	BPicture picture;
	if (data.Unflatten(picture) != B_OK) {
		printf("upload failed\n");
		return false;
	}
	view->DrawPicture(&picture, BPoint(0, 0));
	view->Sync();

	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());

	// A layer far larger than the view is still drawn where it is seen:
	// red at half opacity on white.
	view->SetHighColor(255, 0, 0);
	view->BeginLayer(128);
	view->FillRect(BRect(-1e9, 20, 1e9, 40));
	view->EndLayer();
	rgb_color color = view_pixel(view, BPoint(100, 30));
	if (color.red < 250 || color.green < 120 || color.green > 135
		|| color.blue < 120 || color.blue > 135) {
		printf("the visible part of a huge layer was not drawn: %d %d %d\n",
			color.red, color.green, color.blue);
		return false;
	}

	return true;
}


int
main()
{
	return run_validation_test("layer_bitmap_size_test", layer_bitmap_case);
}

/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Picture data may clip to a nested picture or to a shape. The app_server
	looked the nested picture up in a list that does not exist for a
	picture without nested pictures, and after clipping to a shape used the
	alpha mask without checking that there was one (an empty shape makes
	none): both dereferenced NULL.

	Uploads pictures with these ops and draws them. The server must ignore
	what it cannot use, and drawing must go on afterwards.
*/


#include "ValidationTest.h"

#include <PictureProtocol.h>


static void
add_clip_to_picture(PictureData& data, int32 token)
{
	BMallocIO op;
	data.Add<int32>(op, token);
	data.Add(op, BPoint(0, 0));
	data.Add<bool>(op, false);
	data.Op(B_PIC_CLIP_TO_PICTURE, op.Buffer(), op.BufferLength());
}


static void
add_draw_picture(PictureData& data, int32 token)
{
	BMallocIO op;
	data.Add(op, BPoint(0, 0));
	data.Add<int32>(op, token);
	data.Op(B_PIC_DRAW_PICTURE, op.Buffer(), op.BufferLength());
}


static void
add_clip_to_shape(PictureData& data, uint32 opCount, uint32 pointCount,
	bool inverse)
{
	BMallocIO op;
	data.Add<bool>(op, inverse);
	data.Add<uint32>(op, opCount);
	data.Add<uint32>(op, pointCount);
	for (uint32 i = 0; i < opCount; i++)
		data.Add<uint32>(op, 0x80000000 | 0x10000000 | 2);
			// move to, line to, two points
	for (uint32 i = 0; i < pointCount; i++)
		data.Add(op, BPoint(10 * i, 10 * i));
	data.Op(B_PIC_CLIP_TO_SHAPE, op.Buffer(), op.BufferLength());
}


static bool
draw(BView* view, PictureData& data, const char* what)
{
	BPicture picture;
	status_t status = data.Unflatten(picture);
	if (status != B_OK) {
		printf("%s: upload failed: %s\n", what, strerror(status));
		return false;
	}
	view->PushState();
	view->DrawPicture(&picture, BPoint(0, 0));
	view->PopState();
	view->Sync();
	return true;
}


static bool
picture_clip_case(BWindow* window, BView* view)
{
	bool ok = true;

	static const int32 kTokens[] = { 0, 1, -1, 0x7fffffff, (int32)0x80000000 };
	for (size_t i = 0; i < sizeof(kTokens) / sizeof(kTokens[0]); i++) {
		PictureData clip;
		add_clip_to_picture(clip, kTokens[i]);
		ok &= draw(view, clip, "clip to picture");

		PictureData nested;
		add_draw_picture(nested, kTokens[i]);
		ok &= draw(view, nested, "draw picture");
	}

	static const uint32 kShapes[][2] = { { 0, 0 }, { 1, 0 }, { 0, 3 },
		{ 1, 1 }, { 5, 2 } };
	for (size_t i = 0; i < sizeof(kShapes) / sizeof(kShapes[0]); i++) {
		for (int32 inverse = 0; inverse < 2; inverse++) {
			PictureData shape;
			add_clip_to_shape(shape, kShapes[i][0], kShapes[i][1],
				inverse != 0);
			ok &= draw(view, shape, "clip to shape");
		}
	}

	// the view still draws
	view->SetHighColor(0, 0, 255);
	view->FillRect(view->Bounds());
	rgb_color color = view_pixel(view, BPoint(100, 100));
	if (color.red != 0 || color.green != 0 || color.blue != 255) {
		printf("drawing after the pictures: %d %d %d\n", color.red,
			color.green, color.blue);
		ok = false;
	}

	return ok;
}


int
main()
{
	return run_validation_test("picture_clip_test", picture_clip_case);
}

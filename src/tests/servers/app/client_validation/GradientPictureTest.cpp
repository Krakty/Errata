/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A gradient in picture data starts with the number of its color stops.
	BGradient::Unflatten() read that many stops without noticing that the
	data had ended (a short read is not an error code), and added the last
	stop it had read again and again: with a count of 2^31 - 1 until the
	app_server had no memory left, in the thread that draws the window.

	Uploads pictures whose gradients announce more stops than they hold, or
	end early, and draws them. The server must skip these ops, and a
	gradient recorded through the API must still be drawn.
*/


#include "ValidationTest.h"

#include <GradientLinear.h>
#include <PictureProtocol.h>


static void
add_gradient_op(PictureData& data, int32 type, int32 stopCount,
	int32 stopsSent, int32 floatsSent)
{
	BMallocIO op;
	data.Add(op, BRect(10, 10, 100, 100));
	data.Add<int32>(op, type);
	data.Add<int32>(op, stopCount);
	for (int32 i = 0; i < stopsSent; i++) {
		BGradient::ColorStop stop(255, 0, 0, 255, 255.0f * i);
		data.Add(op, stop);
	}
	for (int32 i = 0; i < floatsSent; i++)
		data.Add<float>(op, 10.0f * i);
	data.Op(B_PIC_FILL_RECT_GRADIENT, op.Buffer(), op.BufferLength());
}


static bool
gradient_case(BWindow* window, BView* view)
{
	bool ok = true;

	static const int32 kGradients[][4] = {
		// type, stops announced, stops sent, floats sent
		{ BGradient::TYPE_LINEAR, 0x7fffffff, 1, 0 },
		{ BGradient::TYPE_LINEAR, 0x7fffffff, 0, 0 },
		{ BGradient::TYPE_LINEAR, 1000000, 2, 4 },
		{ BGradient::TYPE_LINEAR, 2, 2, 3 },
		{ BGradient::TYPE_LINEAR, 2, 2, 0 },
		{ BGradient::TYPE_RADIAL_FOCUS, 2, 2, 4 },
		{ BGradient::TYPE_CONIC, 3, 2, 3 },
		{ BGradient::TYPE_NONE, 0x7fffffff, 1, 0 },
		{ 77, 2, 2, 4 },
		{ BGradient::TYPE_LINEAR, -1, 2, 4 }
	};

	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());
	for (size_t i = 0; i < sizeof(kGradients) / sizeof(kGradients[0]); i++) {
		PictureData data;
		add_gradient_op(data, kGradients[i][0], kGradients[i][1],
			kGradients[i][2], kGradients[i][3]);
		BPicture picture;
		if (data.Unflatten(picture) != B_OK) {
			printf("upload failed\n");
			return false;
		}
		view->DrawPicture(&picture, BPoint(0, 0));
		view->Sync();
	}

	// a gradient that announces more stops than the data holds is not
	// drawn
	rgb_color color = view_pixel(view, BPoint(50, 50));
	if (color.red != 255 || color.green != 255 || color.blue != 255) {
		printf("an incomplete gradient was drawn: %d %d %d\n", color.red,
			color.green, color.blue);
		ok = false;
	}

	// a recorded gradient is
	BGradientLinear gradient(BPoint(10, 10), BPoint(100, 10));
	gradient.AddColor(make_color(0, 0, 255), 0);
	gradient.AddColor(make_color(0, 255, 0), 255);
	view->BeginPicture(new BPicture);
	view->FillRect(BRect(10, 10, 100, 100), gradient);
	BPicture* recorded = view->EndPicture();
	view->DrawPicture(recorded, BPoint(0, 0));
	rgb_color left = view_pixel(view, BPoint(12, 50));
	rgb_color right = view_pixel(view, BPoint(98, 50));
	delete recorded;
	if (left.blue < 200 || left.green > 50 || right.green < 200
		|| right.blue > 50) {
		printf("the recorded gradient was not drawn: left %d %d %d, right "
			"%d %d %d\n", left.red, left.green, left.blue, right.red,
			right.green, right.blue);
		ok = false;
	}

	return ok;
}


int
main()
{
	return run_validation_test("gradient_picture_test", gradient_case,
		60000000);
}

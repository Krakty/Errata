/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A picture read from a file may hold the op that blends a layer. The
	app_server recorded such an op with a pointer to its own Layer object in
	the data, and on playback used whatever pointer the picture named: with
	a damaged or made-up picture, any address.

	Uploads pictures with one blend-layer op each, naming addresses and
	indices, and draws them. The app_server must ignore the op.
*/


#include "ValidationTest.h"

#include <PictureProtocol.h>


static bool
blend_layer_case(BWindow* window, BView* view)
{
	static const uint64 kValues[] = { 1, 0, 0x1000, 0xdeadbeefcafeULL,
		0xffffffffffffffffULL };

	for (size_t i = 0; i < sizeof(kValues) / sizeof(kValues[0]); i++) {
		// once as wide as a pointer (what the server used to record), once
		// as the 32 bit index it records now
		for (uint32 size = 4; size <= 8; size += 4) {
			PictureData data;
			data.Op(B_PIC_BLEND_LAYER, &kValues[i], size);

			BPicture picture;
			status_t status = data.Unflatten(picture);
			if (status != B_OK) {
				printf("upload failed: %s\n", strerror(status));
				return false;
			}
			view->DrawPicture(&picture, BPoint(10, 10));
			view->Sync();
		}
	}

	// A layer of the view's own, with a picture inside that names layer 0:
	// the index must not reach the layers of the picture being recorded.
	PictureData data;
	uint32 index = 0;
	data.Op(B_PIC_BLEND_LAYER, &index, sizeof(index));
	BPicture picture;
	if (data.Unflatten(picture) != B_OK)
		return false;

	view->BeginLayer(128);
	view->BeginLayer(200);
	view->FillRect(BRect(10, 10, 50, 50));
	view->EndLayer();
	view->DrawPicture(&picture, BPoint(0, 0));
	view->EndLayer();
	view->Sync();

	return true;
}


int
main()
{
	return run_validation_test("blend_layer_picture_test", blend_layer_case);
}

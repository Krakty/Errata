/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Clipping regions from a client.

	While a picture is recorded, the app_server read the message of
	ConstrainClippingRegion() as if it began with a 32 bit count, where
	BView sends a one byte flag: it then took part of the region's bounds
	for the number of rectangles, so the clipping was never recorded, and
	with large coordinates it asked for a huge allocation. A region message
	could announce up to 2^27 rectangles without holding any, and BRegion
	wrote to the result of the allocation without checking it.

	Records pictures with clipping regions, and sends a region message that
	announces more rectangles than it holds. The server must read the
	former as they are sent and refuse the latter.
	(The clipping of a picture is not recorded yet.)
*/


// for the window's link to the app_server, to send a message that BView
// does not produce
#define private public
#include <Window.h>
#undef private

#include "ValidationTest.h"

#include <PortLink.h>
#include <Region.h>
#include <ServerProtocol.h>


static bool
clip_region_case(BWindow* window, BView* view)
{
	bool ok = true;

	// the coordinates that became a count
	static const float kLeft[] = { 500000, 10, 0x00ffffff, -1, 16777216.0f };
	for (size_t i = 0; i < sizeof(kLeft) / sizeof(kLeft[0]); i++) {
		BRegion region;
	region.Set(BRect(kLeft[i], 0, kLeft[i] + 10, 10));
		view->BeginPicture(new BPicture);
		view->ConstrainClippingRegion(&region);
		view->FillRect(BRect(0, 0, 10, 10));
		view->ConstrainClippingRegion(NULL);
		BPicture* picture = view->EndPicture();
		view->DrawPicture(picture, BPoint(0, 0));
		view->Sync();
		delete picture;
	}

	// a region with many rectangles
	BRegion many;
	for (int32 i = 0; i < 2000; i++)
		many.Include(BRect(2 * i, 2 * i, 2 * i, 2 * i));
	view->BeginPicture(new BPicture);
	view->ConstrainClippingRegion(&many);
	view->ConstrainClippingRegion(NULL);
	delete view->EndPicture();

	// more rectangles announced than sent, in a picture and outside
	static const int32 kCounts[] = { 0x07ffffff, 0x04000000, 100000, 5000, 2,
		-1 };
	for (int32 recording = 0; recording < 2; recording++) {
		for (size_t i = 0; i < sizeof(kCounts) / sizeof(kCounts[0]); i++) {
			if (recording != 0)
				view->BeginPicture(new BPicture);
			view->SetPenSize(1);
				// makes the view the current one of the link
			window->fLink->StartMessage(AS_VIEW_SET_CLIP_REGION);
			window->fLink->Attach<bool>(true);
			window->fLink->Attach<int32>(kCounts[i]);
			clipping_rect bounds = { 0, 0, 100, 100 };
			window->fLink->Attach<clipping_rect>(bounds);
			window->fLink->Attach<clipping_rect>(bounds);
			window->fLink->Flush();
			view->Sync();
			if (recording != 0)
				delete view->EndPicture();
			view->ConstrainClippingRegion(NULL);
		}
	}

	return ok;
}


int
main()
{
	return run_validation_test("clip_region_test", clip_region_case);
}

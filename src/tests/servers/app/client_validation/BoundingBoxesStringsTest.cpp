/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	AS_GET_BOUNDINGBOXES_STRINGS: the app_server did not check the string
	count or whether the strings were in the message. With a count and no
	strings it laid out, and then freed, pointers that it had never set.

	BFont::GetBoundingBoxesForStrings() does not send such a message, so
	this test writes it to the application's link itself. The server must
	answer with an error, and the proper call must still work.
*/


#include "ValidationTest.h"

#include <AppServerLink.h>
#include <ServerProtocol.h>


static status_t
send_request(int32 numStrings, int32 stringsSent, int32 deltasSent)
{
	BFont font(be_plain_font);

	BPrivate::AppServerLink link;
	link.StartMessage(AS_GET_BOUNDINGBOXES_STRINGS);
	link.Attach<uint16>(font.FamilyAndStyle() >> 16);
	link.Attach<uint16>(font.FamilyAndStyle() & 0xffff);
	link.Attach<float>(font.Size());
	link.Attach<float>(0.0f);
	link.Attach<float>(90.0f);
	link.Attach<float>(0.0f);
	link.Attach<uint8>(font.Spacing());
	link.Attach<uint32>(font.Flags());
	link.Attach<font_metric_mode>(B_SCREEN_METRIC);
	link.Attach<int32>(numStrings);
	for (int32 i = 0; i < stringsSent; i++)
		link.AttachString("some text");
	escapement_delta delta = { 0, 0 };
	for (int32 i = 0; i < deltasSent; i++)
		link.Attach<escapement_delta>(delta);

	int32 code = B_ERROR;
	status_t status = link.FlushWithReply(code);
	return status != B_OK ? status : (status_t)code;
}


static bool
bounding_boxes_case(BWindow* window, BView* view)
{
	static const int32 kRequests[][3] = {
		{ 4, 0, 0 },			// pointers on the server's stack
		{ 100, 0, 0 },			// and in its heap
		{ 4, 2, 0 },
		{ 4, 4, 2 },
		{ 5, 4, 4 },
		{ -1, 0, 0 },
		{ -1, 4, 4 },
		{ 0x7fffffff, 1, 1 },
		{ 0x40000000, 4, 4 },
		{ 0x10000000, 0, 0 }
	};

	bool ok = true;
	for (size_t i = 0; i < sizeof(kRequests) / sizeof(kRequests[0]); i++) {
		// several times: what the uninitialized pointers are varies
		for (int32 j = 0; j < 20; j++) {
			status_t status = send_request(kRequests[i][0], kRequests[i][1],
				kRequests[i][2]);
			if (status == B_OK) {
				printf("%" B_PRId32 " strings announced, %" B_PRId32
					" strings and %" B_PRId32 " deltas sent: no error\n",
					kRequests[i][0], kRequests[i][1], kRequests[i][2]);
				ok = false;
				break;
			}
		}
	}

	// a complete message is answered
	if (send_request(4, 4, 4) != B_OK) {
		printf("a complete message was refused\n");
		ok = false;
	}

	// and so is the call of the API
	const char* strings[] = { "one", "another one" };
	BRect boxes[2];
	BFont font(be_plain_font);
	font.GetBoundingBoxesForStrings(strings, 2, B_SCREEN_METRIC, NULL, boxes);
	if (!boxes[0].IsValid() || !boxes[1].IsValid()
		|| boxes[1].Width() <= boxes[0].Width()) {
		printf("GetBoundingBoxesForStrings() failed\n");
		ok = false;
	}

	return ok;
}


int
main()
{
	return run_validation_test("bounding_boxes_strings_test",
		bounding_boxes_case);
}

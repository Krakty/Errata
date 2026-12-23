/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	DrawString() with glyph locations: the app_server compared the location
	count with the number of UTF-8 characters, but its layout loop takes
	every stray continuation byte for a character, and read one location
	for each of them, past the end of the array. Pictures were played
	without any comparison, even for proper text.

	Draws strings with fewer locations than the layout needs glyphs,
	directly, while recording a picture, and from uploaded picture data.
	The server must ignore the call (the pen stays where it was), and a
	proper call must still move the pen.
*/


#include "ValidationTest.h"

#include <PictureProtocol.h>

#include <stdlib.h>


static bool
pen_stays(BView* view, const char* string, int32 length,
	const BPoint* locations, int32 count, const char* what)
{
	view->MovePenTo(5, 5);
	view->DrawString(string, length, locations, count);
	BPoint pen = view->PenLocation();
	if (pen != BPoint(5, 5)) {
		printf("%s: drawn, pen at %g, %g\n", what, pen.x, pen.y);
		return false;
	}
	return true;
}


static void
add_string_op(PictureData& data, uint32 locationCount, const char* string,
	int32 length)
{
	BMallocIO op;
	data.Add<uint32>(op, locationCount);
	for (uint32 i = 0; i < locationCount; i++)
		data.Add(op, BPoint(10 + i, 20));
	data.Add<int32>(op, length);
	op.Write(string, length);
	data.Op(B_PIC_DRAW_STRING_LOCATIONS, op.Buffer(), op.BufferLength());
}


static bool
draw_string_case(BWindow* window, BView* view)
{
	const int32 kLength = 60000;
	char* stray = (char*)malloc(kLength + 1);
	char* valid = (char*)malloc(kLength + 1);
	BPoint* locations = (BPoint*)malloc(1000 * sizeof(BPoint));
	if (stray == NULL || valid == NULL || locations == NULL)
		return false;
	memset(stray, 0x80, kLength);
	stray[0] = 'a';
	stray[kLength] = '\0';
	memset(valid, 'b', kLength);
	valid[kLength] = '\0';
	for (int32 i = 0; i < 1000; i++)
		locations[i].Set(10 + i, 20);

	bool ok = true;

	// one location (on the server's stack), 60000 glyphs
	ok &= pen_stays(view, stray, kLength, locations, 1, "stray bytes, 1");
	// 600 locations (on the server's heap), 60000 glyphs
	ok &= pen_stays(view, stray, kLength, locations, 600, "stray bytes, 600");
	// a lead byte without its continuation bytes, then stray ones
	stray[0] = (char)0xf1;
	ok &= pen_stays(view, stray, kLength, locations, 2, "lead byte");
	stray[0] = 'a';
	// proper text was refused before as well
	ok &= pen_stays(view, valid, kLength, locations, 1, "valid text");

	// the same while a picture is recorded
	view->BeginPicture(new BPicture);
	ok &= pen_stays(view, stray, kLength, locations, 1, "recording, 1");
	ok &= pen_stays(view, stray, kLength, locations, 600, "recording, 600");
	BPicture* recorded = view->EndPicture();
	view->DrawPicture(recorded, BPoint(0, 0));
	view->Sync();
	delete recorded;

	// picture data: counts that do not match the string
	PictureData data;
	add_string_op(data, 1, stray, kLength);
	add_string_op(data, 1, valid, kLength);
	add_string_op(data, 600, stray, kLength);
	add_string_op(data, 0, valid, 100);
	add_string_op(data, 3, "\xf1", 1);
	BPicture picture;
	if (data.Unflatten(picture) != B_OK) {
		printf("upload failed\n");
		ok = false;
	} else {
		view->DrawPicture(&picture, BPoint(0, 0));
		view->Sync();
	}

	// a proper call is drawn: the pen moves behind the last glyph
	view->MovePenTo(5, 5);
	view->DrawString("Hello", 5, locations, 5);
	BPoint pen = view->PenLocation();
	if (pen == BPoint(5, 5)) {
		printf("a proper call was not drawn\n");
		ok = false;
	}
	// and so is invalid UTF-8 with a location for each of its glyphs
	view->MovePenTo(5, 5);
	view->DrawString(stray, 500, locations, 500);
	pen = view->PenLocation();
	if (pen == BPoint(5, 5)) {
		printf("stray bytes with enough locations were not drawn\n");
		ok = false;
	}

	free(stray);
	free(valid);
	free(locations);
	return ok;
}


int
main()
{
	return run_validation_test("draw_string_locations_test",
		draw_string_case);
}

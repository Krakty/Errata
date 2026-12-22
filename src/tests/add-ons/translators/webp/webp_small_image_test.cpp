/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The WebP translator did not identify an image shorter than 256 bytes:
	DerivedIdentify() insisted on reading that much. Tracker stores image
	thumbnails as WebP in the "Media:Thumbnail" attribute, and the 128x128
	thumbnail of a plain image is about 140 bytes, so Tracker could not read
	it back and drew an empty icon (found with Haiku ticket #18637).

	This test identifies and decodes such a thumbnail (made by Tracker from a
	plain yellow image) with the translators in the given folder.

	Usage: webp_small_image_test [translator folder]
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <DataIO.h>
#include <TranslatorRoster.h>


static const uint8 kThumbnail[] = {
	0x52, 0x49, 0x46, 0x46, 0x82, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
	0x56, 0x50, 0x38, 0x20, 0x76, 0x00, 0x00, 0x00, 0x70, 0x08, 0x00, 0x9d,
	0x01, 0x2a, 0x80, 0x00, 0x80, 0x00, 0x3e, 0xb5, 0x5a, 0xaa, 0x50, 0xa7,
	0x25, 0x23, 0xa2, 0xa0, 0x88, 0x00, 0xe0, 0x16, 0x89, 0x69, 0x6e, 0xe1,
	0x74, 0x66, 0x08, 0xe0, 0x1f, 0x60, 0x3f, 0x40, 0x24, 0x7d, 0x41, 0x79,
	0xc0, 0xa9, 0x10, 0x6a, 0x93, 0x21, 0x2c, 0x4e, 0x39, 0x40, 0x51, 0x4a,
	0xbd, 0xce, 0xb4, 0x4b, 0x7b, 0xeb, 0x1f, 0x5a, 0x25, 0xbd, 0xf5, 0x8f,
	0xad, 0x12, 0xde, 0xfa, 0xc7, 0xd6, 0x89, 0x6f, 0x7d, 0x63, 0xe2, 0x00,
	0x00, 0xfe, 0xfe, 0x5b, 0x88, 0xff, 0xff, 0x5e, 0x8f, 0xff, 0xf3, 0xd1,
	0xff, 0xfe, 0x7a, 0x3f, 0xc9, 0x47, 0xfc, 0xed, 0x5b, 0x1f, 0x65, 0x32,
	0x3e, 0xd9, 0xef, 0x44, 0xd2, 0x53, 0x6a, 0x6f, 0x61, 0x06, 0x31, 0x46,
	0x67, 0xe5, 0x4f, 0x58, 0x40, 0x00
};


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1]
		: "/boot/system/add-ons/Translators";

	// the decoded image is a BBitmap, which needs the app_server
	BApplication app("application/x-vnd.RenkuOS-webp-small-image-test");

	BTranslatorRoster roster;
	status_t status = roster.AddTranslators(path);
	if (status != B_OK) {
		fprintf(stderr, "AddTranslators(%s): %s\n", path, strerror(status));
		return 2;
	}
	translator_id* ids = NULL;
	int32 count = 0;
	roster.GetAllTranslators(&ids, &count);
	delete[] ids;
	if (count == 0) {
		fprintf(stderr, "%s: %" B_PRId32 " translators loaded\n", path, count);
		return 2;
	}

	BMemoryIO data(kThumbnail, sizeof(kThumbnail));
	translator_info info;
	status = roster.Identify(&data, NULL, &info, 0, NULL,
		B_TRANSLATOR_BITMAP);
	printf("Identify() of a %zu byte WebP image: %s%s%s\n",
		sizeof(kThumbnail), strerror(status), status == B_OK ? ", " : "",
		status == B_OK ? info.MIME : "");

	data.Seek(0, SEEK_SET);
	BBitmapStream stream;
	BBitmap* bitmap = NULL;
	status_t translated = roster.Translate(&data, NULL, NULL, &stream,
		B_TRANSLATOR_BITMAP);
	if (translated == B_OK)
		translated = stream.DetachBitmap(&bitmap);
	if (translated == B_OK) {
		BRect bounds = bitmap->Bounds();
		printf("Translate(): %gx%g bitmap\n", bounds.Width() + 1,
			bounds.Height() + 1);
		if (bounds.IntegerWidth() != 127 || bounds.IntegerHeight() != 127)
			translated = B_BAD_DATA;
	} else
		printf("Translate(): %s\n", strerror(translated));
	delete bitmap;

	if (status != B_OK || translated != B_OK) {
		printf("FAIL: the small WebP image was not read\n");
		return 1;
	}
	printf("PASS: the small WebP image was read\n");
	return 0;
}

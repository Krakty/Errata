/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #19885: CMAP8 conversions crashed once a
	process had deleted its first BApplication. The default PaletteConverter
	was set up once per process and kept a pointer to the system colour map
	in that application's app_server shared memory, which went away with the
	application.

	Creates and deletes BApplications in a row and converts between B_RGB32
	and B_CMAP8 bitmaps in each, checking the round trip of palette colours.
*/


#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>

#include <stdio.h>
#include <string.h>


static int
convert_round(int round)
{
	BBitmap rgb(BRect(0, 0, 15, 15), B_RGB32);
	BBitmap cmap(BRect(0, 0, 15, 15), B_CMAP8);

	// 256 distinct palette indices into the CMAP8 bitmap
	uint8 indices[256];
	for (int i = 0; i < 256; i++)
		indices[i] = i;
	cmap.ImportBits(indices, sizeof(indices), 16, 0, B_CMAP8);

	// CMAP8 -> RGB32 -> CMAP8. The way back goes through the 15 bit
	// inverse map, so a few close palette colours don't come back as the
	// same index; but every round must give the same result as the first.
	if (rgb.ImportBits(&cmap) != B_OK) {
		printf("FAIL: round %d: CMAP8 -> RGB32 import failed\n", round);
		return 1;
	}
	BBitmap back(BRect(0, 0, 15, 15), B_CMAP8);
	if (back.ImportBits(&rgb) != B_OK) {
		printf("FAIL: round %d: RGB32 -> CMAP8 import failed\n", round);
		return 1;
	}

	static uint8 sFirstResult[256];
	const uint8* result = (const uint8*)back.Bits();
	int mismatches = 0;
	for (int i = 0; i < 256; i++) {
		uint8 index = result[(i / 16) * back.BytesPerRow() + i % 16];
		if (round == 0)
			sFirstResult[i] = index;
		else if (index != sFirstResult[i])
			mismatches++;
	}

	if (mismatches > 0) {
		printf("FAIL: round %d: %d colours differ from the first round\n",
			round, mismatches);
		return 1;
	}

	return 0;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int rounds = 5;
	int failures = 0;
	for (int i = 0; i < rounds; i++) {
		BApplication* app
			= new BApplication("application/x-vnd.RenkuOS-cmap8-after-app");
		failures += convert_round(i);
		delete app;
		printf("round %d done\n", i);
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

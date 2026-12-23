/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A B_BITMAP_WILL_OVERLAY bitmap on a graphics driver without overlay
	support has to fail with B_NOT_SUPPORTED, not B_NO_MEMORY: clients like
	MediaPlayer reported "Out of memory" for every video and fell back to
	normal bitmaps without knowing why.

	The bitmap that could not be created has no data, and says so: Bits()
	and LockBits() took the data pointer of such a bitmap, NULL, for the
	structure an overlay bitmap shares with the app_server, and crashed.

	Run it on a display without overlay support (QEMU -vga std or
	virtio-gpu).
*/


#include <Application.h>
#include <Bitmap.h>

#include <stdio.h>
#include <string.h>


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
		// what was printed is seen even if the test crashes
	BApplication app("application/x-vnd.RenkuOS-overlay-unsupported-test");

	BBitmap bitmap(BRect(0, 0, 1919, 1079),
		B_BITMAP_WILL_OVERLAY | B_BITMAP_RESERVE_OVERLAY_CHANNEL, B_RGB32);
	status_t status = bitmap.InitCheck();
	printf("overlay bitmap: %s\n", strerror(status));

	if (status == B_OK) {
		printf("SKIP: this display supports overlays\n");
		return 0;
	}
	if (status != B_NOT_SUPPORTED) {
		printf("FAIL: expected \"%s\"\n", strerror(B_NOT_SUPPORTED));
		return 1;
	}

	// the failed bitmap can be asked for its data without crashing
	uint32 state = 0;
	status_t lockStatus = bitmap.LockBits(&state);
	printf("LockBits() of the failed bitmap: %s\n", strerror(lockStatus));
	if (lockStatus == B_OK) {
		printf("FAIL: the bits of a bitmap without data were locked\n");
		return 1;
	}
	bitmap.UnlockBits();
	if (bitmap.Bits() != NULL || bitmap.BitsLength() != 0) {
		printf("FAIL: the failed bitmap has data (%p, %d bytes)\n",
			bitmap.Bits(), (int)bitmap.BitsLength());
		return 1;
	}

	// a normal bitmap of the same size works
	BBitmap normal(BRect(0, 0, 1919, 1079), 0, B_RGB32);
	if (normal.InitCheck() != B_OK) {
		printf("FAIL: a normal bitmap fails as well: %s\n",
			strerror(normal.InitCheck()));
		return 1;
	}
	printf("PASS\n");
	return 0;
}

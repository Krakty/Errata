/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	BIconUtils::GetSystemIcon() deleted the bitmap of its caller when there
	was no icon of the name given. The callers keep using their bitmap, and
	delete it themselves, or have it as a member or on the stack.

	Asks for an icon that does not exist, with a bitmap that tells when it
	is deleted, and for one that exists.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <IconUtils.h>


static bool sDeleted;


class TrackedBitmap : public BBitmap {
public:
	TrackedBitmap()
		:
		BBitmap(BRect(0, 0, 31, 31), 0, B_RGBA32)
	{
	}

	virtual ~TrackedBitmap()
	{
		sDeleted = true;
	}
};


int
main()
{
	BApplication app("application/x-vnd.Errata-SystemIconMissingTest");
	int failures = 0;

	TrackedBitmap* bitmap = new TrackedBitmap;
	status_t status = BIconUtils::GetSystemIcon("no-such-icon-at-all", bitmap);
	printf("GetSystemIcon() of an icon that does not exist: %s, the "
		"caller's bitmap was %s\n", strerror(status),
		sDeleted ? "DELETED" : "left alone");
	if (status == B_OK || sDeleted)
		failures++;

	if (!sDeleted) {
		// and it can still be used
		status = BIconUtils::GetSystemIcon("dialog-information", bitmap);
		printf("GetSystemIcon(\"dialog-information\") into the same bitmap: "
			"%s\n", strerror(status));
		if (status != B_OK)
			failures++;
		delete bitmap;
	}

	printf(failures == 0 ? "PASS\n" : "FAIL\n");
	return failures == 0 ? 0 : 1;
}

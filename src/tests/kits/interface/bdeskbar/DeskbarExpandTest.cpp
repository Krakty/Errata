/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that BDeskbar::Expand() does not move the Deskbar (ticket #17200).

	A Deskbar across the top or the bottom of the screen is always expanded.
	Expand(false) used to turn it into the mini Deskbar in the top left
	corner, so Location() changed from B_DESKBAR_TOP or B_DESKBAR_BOTTOM to
	B_DESKBAR_LEFT_TOP or B_DESKBAR_LEFT_BOTTOM; the BDeskbar::Location unit
	test failed its assert() there. The vertical Deskbar must still expand
	and collapse.

	Runs against the running Deskbar and restores its location at the end.
	Returns 0 when all checks pass.
*/


#include <Application.h>
#include <Deskbar.h>
#include <OS.h>

#include <stdio.h>


static int sFailures = 0;


static const char*
LocationName(deskbar_location location)
{
	switch (location) {
		case B_DESKBAR_TOP:
			return "top";
		case B_DESKBAR_BOTTOM:
			return "bottom";
		case B_DESKBAR_LEFT_TOP:
			return "left top";
		case B_DESKBAR_RIGHT_TOP:
			return "right top";
		case B_DESKBAR_LEFT_BOTTOM:
			return "left bottom";
		case B_DESKBAR_RIGHT_BOTTOM:
			return "right bottom";
	}
	return "unknown";
}


static void
Check(BDeskbar& deskbar, const char* step, deskbar_location location,
	bool expanded)
{
	// The Deskbar changes its state asynchronously.
	snooze(300000);

	bool isExpanded;
	deskbar_location current = deskbar.Location(&isExpanded);
	bool ok = current == location && isExpanded == expanded;
	printf("%s %s: location %s, expanded %d (want %s, %d)\n",
		ok ? "PASS" : "FAIL", step, LocationName(current), isExpanded,
		LocationName(location), expanded);
	if (!ok)
		sFailures++;
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-DeskbarExpandTest");
	BDeskbar deskbar;

	bool originalExpanded;
	deskbar_location original = deskbar.Location(&originalExpanded);

	const deskbar_location horizontal[]
		= { B_DESKBAR_TOP, B_DESKBAR_BOTTOM };
	for (size_t i = 0; i < sizeof(horizontal) / sizeof(horizontal[0]); i++) {
		deskbar_location location = horizontal[i];
		deskbar.SetLocation(location);
		Check(deskbar, "SetLocation", location, true);
		deskbar.Expand(false);
		Check(deskbar, "Expand(false) of a horizontal Deskbar", location,
			true);
		deskbar.Expand(true);
		Check(deskbar, "Expand(true) of a horizontal Deskbar", location,
			true);
	}

	const deskbar_location vertical[]
		= { B_DESKBAR_LEFT_TOP, B_DESKBAR_RIGHT_TOP };
	for (size_t i = 0; i < sizeof(vertical) / sizeof(vertical[0]); i++) {
		deskbar_location location = vertical[i];
		deskbar.SetLocation(location, true);
		Check(deskbar, "SetLocation expanded", location, true);
		deskbar.Expand(false);
		Check(deskbar, "Expand(false) of a vertical Deskbar", location, false);
		deskbar.Expand(true);
		Check(deskbar, "Expand(true) of a vertical Deskbar", location, true);
	}

	deskbar.SetLocation(original, originalExpanded);
	snooze(300000);

	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

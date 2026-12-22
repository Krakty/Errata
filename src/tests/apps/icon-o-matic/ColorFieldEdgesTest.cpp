/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Ticket #18409: Icon-O-Matic's colour field could not select pure black:
	at the bottom edge the value came out as 1/height instead of 0, so one of
	the RGB components stayed at 1. The marker can only go to the last pixel
	(width - 1, height - 1), but the position was divided by the pixel count.

	Puts the marker at the corners of a hue field (saturation x value) and
	checks that the values reach exactly 0 and 1.
*/


#include <math.h>
#include <stdio.h>

#include <Application.h>
#include <Message.h>
#include <Rect.h>

#include "ColorField.h"


static int sFailures = 0;


static void
check_corner(ColorField* field, BPoint where, float expectedSaturation,
	float expectedValue, const char* name)
{
	field->PositionMarkerAt(where);

	BMessage message('test');
	field->Invoke(&message);

	float saturation = -1;
	float value = -1;
	message.FindFloat("value", 0, &saturation);
	message.FindFloat("value", 1, &value);

	bool ok = fabsf(saturation - expectedSaturation) < 1e-6
		&& fabsf(value - expectedValue) < 1e-6;
	printf("%s: %s corner: saturation %g (expected %g), value %g "
		"(expected %g)\n", ok ? "ok" : "FAIL", name, saturation,
		expectedSaturation, value, expectedValue);
	if (!ok)
		sFailures++;
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-ColorFieldEdgesTest");

	ColorField* field = new ColorField(BPoint(0, 0), H_SELECTED, 1.0 / 3,
		B_VERTICAL, B_NO_BORDER);
	BRect bounds = field->Bounds();
	printf("field %g x %g pixels\n", field->Width(), field->Height());

	// points beyond the edges, the marker is constrained to the field
	check_corner(field, bounds.LeftTop() - BPoint(10, 10), 0, 1, "top left");
	check_corner(field, bounds.RightTop() + BPoint(10, -10), 1, 1,
		"top right");
	check_corner(field, bounds.LeftBottom() + BPoint(-10, 10), 0, 0,
		"bottom left (black)");
	check_corner(field, bounds.RightBottom() + BPoint(10, 10), 1, 0,
		"bottom right (black)");

	delete field;

	printf(sFailures == 0 ? "PASS\n" : "FAIL\n");
	return sFailures == 0 ? 0 : 1;
}

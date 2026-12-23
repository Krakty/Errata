/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Helper for default_frame_font_scale_test.sh: prints the size of the
 * system's plain font and, if a size is given, sets it (as the Appearance
 * preferences do). Applications started afterwards use the new size.
 *
 *	PlainFontSizeHelper [size]
 */


#include <stdio.h>
#include <stdlib.h>

#include <Application.h>
#include <Font.h>


// private font API
extern void _set_system_font_(const char* which, font_family family,
	font_style style, float size);


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-PlainFontSizeHelper");

	font_family family;
	font_style style;
	be_plain_font->GetFamilyAndStyle(&family, &style);
	printf("%g\n", be_plain_font->Size());

	if (argc > 1) {
		float size = atof(argv[1]);
		if (size < 6 || size > 72) {
			fprintf(stderr, "bad size %s\n", argv[1]);
			return 1;
		}
		_set_system_font_("plain", family, style, size);
	}

	return 0;
}

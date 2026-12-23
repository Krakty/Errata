/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Helper for the host-driven Deskbar tests, for what a shell script in the
 * guest can't do with hey:
 *
 *	DeskbarTestHelper color <name> [rrggbb]
 *		prints the UI color <name> (e.g. B_MENU_SELECTED_BACKGROUND_COLOR)
 *		and, if a value is given, sets it.
 *	DeskbarTestHelper settings <file> <name>...
 *		writes a Deskbar settings file in which the boolean settings
 *		<name>... (e.g. superExpando and expandNewTeams, "Show application
 *		expander" and "Expand new applications") are on and all others
 *		have their default value.
 */


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <File.h>
#include <InterfaceDefs.h>
#include <Message.h>


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-DeskbarTestHelper");

	if (argc >= 3 && strcmp(argv[1], "color") == 0) {
		color_which which = which_ui_color(argv[2]);
		if (which == B_NO_COLOR) {
			fprintf(stderr, "unknown color %s\n", argv[2]);
			return 1;
		}

		rgb_color color = ui_color(which);
		printf("%02x%02x%02x\n", color.red, color.green, color.blue);

		if (argc >= 4) {
			unsigned int red, green, blue;
			if (sscanf(argv[3], "%02x%02x%02x", &red, &green, &blue) != 3) {
				fprintf(stderr, "bad color value %s\n", argv[3]);
				return 1;
			}
			set_ui_color(which, make_color(red, green, blue));
		}
		return 0;
	}

	if (argc >= 3 && strcmp(argv[1], "settings") == 0) {
		BMessage settings;
		for (int i = 3; i < argc; i++)
			settings.AddBool(argv[i], true);

		BFile file(argv[2], B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		status_t status = file.InitCheck();
		if (status == B_OK)
			status = settings.Flatten(&file);
		if (status != B_OK) {
			fprintf(stderr, "writing %s failed: %s\n", argv[2],
				strerror(status));
			return 1;
		}
		return 0;
	}

	fprintf(stderr,
		"usage: %s color <name> [rrggbb] | settings <file> <name>...\n",
		argv[0]);
	return 1;
}

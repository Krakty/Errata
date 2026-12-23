/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #16837: with a system language other than English and "Translate
 * application and folder names" on, the tool tips of LaunchBox buttons
 * showed the file names of the applications instead of their translated
 * names.
 *
 * The test sets the preferred language to German with translated names in
 * its own locale roster, points LaunchBox's own LaunchButton at the given
 * applications and compares the first line of each tool tip with the
 * localized name of the file. Applications whose German name equals their
 * file name prove nothing and are skipped; at least one must differ. The
 * German catalogs must be installed.
 *
 *	LaunchBoxToolTipLocaleTest [application path...]
 */


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Entry.h>
#include <LocaleRoster.h>
#include <Message.h>
#include <MutableLocaleRoster.h>
#include <String.h>
#include <ToolTip.h>
#include <Window.h>

#include "LaunchButton.h"


using BPrivate::MutableLocaleRoster;


static const char* const kDefaultPaths[] = {
	"/boot/system/apps/ShowImage",
	"/boot/system/apps/DeskCalc",
	"/boot/system/apps/StyledEdit",
	"/boot/system/apps/DiskProbe"
};


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-launchbox-tool-tip-test");

	const char* const* paths = kDefaultPaths;
	int32 count = sizeof(kDefaultPaths) / sizeof(kDefaultPaths[0]);
	if (argc > 1) {
		paths = argv + 1;
		count = argc - 1;
	}

	// setting the locale changes it for the whole system: put it back
	BMessage oldLanguages;
	BLocaleRoster::Default()->GetPreferredLanguages(&oldLanguages);
	bool oldTranslation
		= BLocaleRoster::Default()->IsFilesystemTranslationPreferred();

	BMessage german;
	german.AddString("language", "de");
	if (MutableLocaleRoster::Default()->SetPreferredLanguages(&german) != B_OK
		|| MutableLocaleRoster::Default()->SetFilesystemTranslationPreferred(
			true) != B_OK) {
		printf("could not set the locale\n");
		return 2;
	}

	BWindow* window = new BWindow(BRect(100, 100, 200, 200), "tool tip test",
		B_TITLED_WINDOW, 0);
	LaunchButton* button = new LaunchButton("button");
	window->AddChild(button);

	int32 checked = 0;
	int32 failures = 0;
	for (int32 i = 0; i < count; i++) {
		entry_ref ref;
		BString localized;
		if (get_ref_for_path(paths[i], &ref) != B_OK
			|| !BEntry(&ref).Exists()
			|| BLocaleRoster::Default()->GetLocalizedFileName(localized, ref)
				!= B_OK
			|| localized == ref.name) {
			printf("%s: no German name, skipped\n", paths[i]);
			continue;
		}

		window->Lock();
		button->SetTo(&ref);
		BTextToolTip* toolTip = dynamic_cast<BTextToolTip*>(
			button->ToolTip());
		BString text(toolTip != NULL ? toolTip->Text() : "");
		window->Unlock();

		int32 lineEnd = text.FindFirst('\n');
		if (lineEnd >= 0)
			text.Truncate(lineEnd);

		checked++;
		bool ok = text == localized;
		if (!ok)
			failures++;
		printf("%s: tool tip \"%s\", localized name \"%s\": %s\n", ref.name,
			text.String(), localized.String(), ok ? "ok" : "WRONG");
	}

	window->Lock();
	window->Quit();

	MutableLocaleRoster::Default()->SetPreferredLanguages(&oldLanguages);
	MutableLocaleRoster::Default()->SetFilesystemTranslationPreferred(
		oldTranslation);

	if (checked == 0) {
		printf("no application with a German name: nothing was tested\n");
		return 2;
	}
	if (failures > 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}

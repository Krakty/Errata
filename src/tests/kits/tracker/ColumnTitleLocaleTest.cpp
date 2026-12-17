/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #7866: the column titles of a Tracker window are stored
	with the folder (and in the default folder template) in the language
	Tracker ran in when they were saved, and were shown in that language
	after the language was changed.

	Archives the "Size" and "Modified" columns as an English Tracker saves
	them, plus a column of a custom attribute, switches this program to
	German, and checks the titles of the restored columns: Tracker's own
	attributes get the German titles from libtracker's catalog, the custom
	one keeps its title. The system's preferred languages are restored
	afterwards.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <LocaleRoster.h>
#include <Message.h>
#include <MutableLocaleRoster.h>
#include <TypeConstants.h>

#include "Attributes.h"
#include "ViewState.h"


using BPrivate::BColumn;
using BPrivate::MutableLocaleRoster;


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-column-title-test");

	BMessage languages;
	BLocaleRoster::Default()->GetPreferredLanguages(&languages);

	BMessage archive;
	BColumn sizeColumn("Size", 80, B_ALIGN_RIGHT, kAttrStatSize,
		B_OFF_T_TYPE, true, false);
	BColumn modifiedColumn("Modified", 150, B_ALIGN_LEFT, kAttrStatModified,
		B_TIME_TYPE, true, false);
	BColumn pagesColumn("Pages", 60, B_ALIGN_RIGHT, "BOOK:pages",
		B_INT32_TYPE, false, true);
	sizeColumn.SetOffset(150);
	modifiedColumn.SetOffset(230);
	pagesColumn.SetOffset(380);
	sizeColumn.ArchiveToMessage(archive);
	modifiedColumn.ArchiveToMessage(archive);
	pagesColumn.ArchiveToMessage(archive);

	BMessage german;
	german.AddString("language", "de");
	MutableLocaleRoster::Default()->SetPreferredLanguages(&german);

	BColumn* size = BColumn::InstantiateFromMessage(archive, 0);
	BColumn* modified = BColumn::InstantiateFromMessage(archive, 1);
	BColumn* pages = BColumn::InstantiateFromMessage(archive, 2);

	MutableLocaleRoster::Default()->SetPreferredLanguages(&languages);

	if (size == NULL || modified == NULL || pages == NULL) {
		printf("could not restore the columns\n");
		return 2;
	}

	printf("restored under German: \"%s\", \"%s\", \"%s\"\n", size->Title(),
		modified->Title(), pages->Title());
	bool pass = strcmp(size->Title(), "Größe") == 0
		&& strcmp(modified->Title(), "Geändert") == 0
		&& strcmp(pages->Title(), "Pages") == 0;
	delete size;
	delete modified;
	delete pages;

	if (!pass) {
		printf("FAIL: expected \"Größe\", \"Geändert\", \"Pages\"\n");
		return 1;
	}
	printf("PASS: Tracker's columns are shown in the current language\n");
	return 0;
}

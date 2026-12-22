/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #12335: Tracker's "replace the item" dialog showed the
	modification times of the two files as "Dec 17 2026, 08:51:09 PM",
	whatever date and time format the user had chosen.

	Formats a file's size and time with the function that writes these lines
	of the dialog, FileStatToString(), with German formatting conventions,
	and checks that the date is in the German format. The system's
	formatting conventions are restored afterwards.
*/


#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <Application.h>
#include <FormattingConventions.h>
#include <Locale.h>
#include <LocaleRoster.h>
#include <MutableLocaleRoster.h>


namespace BPrivate {
	void FileStatToString(struct stat* stat, char* buffer, int32 length);
}

using BPrivate::MutableLocaleRoster;


int
main()
{
	BApplication app("application/x-vnd.RenkuOS-replace-date-test");

	BFormattingConventions saved;
	BLocale::Default()->GetFormattingConventions(&saved);

	struct tm date = {};
	date.tm_year = 2026 - 1900;
	date.tm_mon = 11;
	date.tm_mday = 17;
	date.tm_hour = 20;
	date.tm_min = 51;
	date.tm_sec = 9;
	date.tm_isdst = -1;

	struct stat stat = {};
	stat.st_size = 3;
	stat.st_mtime = mktime(&date);

	MutableLocaleRoster::Default()->SetDefaultFormattingConventions(
		BFormattingConventions("de_DE"));
	char buffer[96];
	BPrivate::FileStatToString(&stat, buffer, sizeof(buffer));
	MutableLocaleRoster::Default()->SetDefaultFormattingConventions(saved);

	printf("with German formats: \"%s\"\n", buffer + 2);
		// skip the leading "\n\t"
	if (strstr(buffer, "17.12.2026") == NULL || strstr(buffer, "20:51") == NULL
		|| strstr(buffer, "PM") != NULL) {
		printf("FAIL: expected the date as 17.12.2026 and the time as "
			"20:51\n");
		return 1;
	}
	printf("PASS: the dialog uses the user's date and time format\n");
	return 0;
}

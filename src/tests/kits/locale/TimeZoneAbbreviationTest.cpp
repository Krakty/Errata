/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Ticket #14791: the long time format showed "8:59:26 AM usphx" instead
	of "8:59:26 AM MST".

	BFormattingConventions replaced the pattern letter 'z' of the long
	format by 'V', which was the commonly used abbreviation of a time zone
	in the ICU of 2010 and has been its short identifier since ICU 51.
*/


#include <stdio.h>
#include <string.h>

#include <FormattingConventions.h>
#include <Language.h>
#include <String.h>
#include <TimeFormat.h>
#include <TimeZone.h>


static bool
check(const char* conventionsID, const char* languageID, const char* zoneID,
	const char* shortID, const char* expectedEnd)
{
	// 15 January 2026, 12:00 UTC: no daylight saving time
	const time_t kTime = 1768478400;

	BLanguage language(languageID);
	BFormattingConventions conventions(conventionsID);
	BTimeFormat format(language, conventions);
	BTimeZone zone(zoneID);

	BString text;
	status_t status = format.Format(text, kTime, B_LONG_TIME_FORMAT, &zone);
	printf("%s, %s: \"%s\"\n", conventionsID, zoneID, text.String());
	if (status != B_OK) {
		printf("\tFormat() failed: %s\n", strerror(status));
		return false;
	}
	if (text.FindFirst(shortID) >= 0) {
		printf("\tshows the identifier \"%s\" of the time zone\n", shortID);
		return false;
	}
	if (expectedEnd != NULL && !text.EndsWith(expectedEnd)) {
		printf("\texpected \"%s\" at the end\n", expectedEnd);
		return false;
	}
	return true;
}


int
main()
{
	bool ok = true;
	ok &= check("en_US", "en", "America/Phoenix", "usphx", "MST");
	ok &= check("en_US", "en", "America/New_York", "usnyc", "EST");
	ok &= check("de_DE", "de", "Europe/Berlin", "deber", "MEZ");
	ok &= check("en_US", "en", "Asia/Tokyo", "jptyo", NULL);

	printf(ok ? "PASS\n" : "FAIL\n");
	return ok ? 0 : 1;
}

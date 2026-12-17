/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	D_FMT and %x must be the locale's numeric date, as in other C libraries.
	Programs take the date separator from D_FMT: GnuCash found no separator
	in "%b %e, %Y" (en_US) and refused '/' in its date fields.
*/

#include <langinfo.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <time.h>


static int
check(const char* locale, const char* dateFormat, const char* date)
{
	if (setlocale(LC_ALL, locale) == NULL) {
		printf("FAIL %s: setlocale failed\n", locale);
		return 1;
	}

	struct tm tm;
	memset(&tm, 0, sizeof(tm));
	tm.tm_year = 2010 - 1900;
	tm.tm_mon = 6;
	tm.tm_mday = 17;

	char buffer[64];
	strftime(buffer, sizeof(buffer), "%x", &tm);

	const char* format = nl_langinfo(D_FMT);
	if (strcmp(format, dateFormat) != 0 || strcmp(buffer, date) != 0) {
		printf("FAIL %s: D_FMT \"%s\", %%x \"%s\" (expected \"%s\", \"%s\")\n",
			locale, format, buffer, dateFormat, date);
		return 1;
	}
	printf("ok   %s: D_FMT \"%s\", %%x \"%s\"\n", locale, format, buffer);
	return 0;
}


int
main()
{
	int failures = 0;
	failures += check("POSIX", "%m/%d/%y", "07/17/10");
	failures += check("en_US.UTF-8", "%m/%d/%Y", "07/17/2010");
	failures += check("en_GB.UTF-8", "%d/%m/%Y", "17/07/2010");
	failures += check("fr_FR.UTF-8", "%d/%m/%Y", "17/07/2010");
	failures += check("de_DE.UTF-8", "%d.%m.%Y", "17.07.2010");
	failures += check("ja_JP.UTF-8", "%Y/%m/%d", "2010/07/17");

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

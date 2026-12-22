/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * BMimeType::SetTo(Type()) (setmime does this) freed its type string
 * before copying it, so the type became garbage: "setmime -dump text/plain"
 * printed "setmime -set" followed by random bytes.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <MimeType.h>


int
main()
{
	int failures = 0;
	const char* types[] = { "text/plain", "text/html", "text/x-email",
		"application/x-vnd.Be-MAIL", "image/png" };

	for (int round = 0; round < 1000; round++) {
		const char* expected = types[round % 5];
		BMimeType type(expected);
		type.SetTo(type.Type());

		// reuse freed memory, as the rest of a program would
		char* other = (char*)malloc(strlen(expected) + 1);
		memset(other, 'x', strlen(expected));
		other[strlen(expected)] = '\0';

		if (type.InitCheck() != B_OK || type.Type() == NULL
			|| strcmp(type.Type(), expected) != 0) {
			if (failures < 5) {
				printf("FAIL: round %d: SetTo(Type()) of %s gave '%s'\n",
					round, expected,
					type.Type() != NULL ? type.Type() : "(null)");
			}
			failures++;
		}
		free(other);
	}

	printf("%d failure(s) in 1000 rounds\n", failures);
	return failures == 0 ? 0 : 1;
}

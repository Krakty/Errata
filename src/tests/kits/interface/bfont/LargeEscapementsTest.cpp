/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Asks app_server for the escapements of long strings.

	The reply to AS_GET_ESCAPEMENTS carries one BPoint per character, and
	another one per character for the offsets. Replies that did not fit into
	one link message never arrived, and the caller waited for them forever
	(WebPositive hung laying out long words this way).

	Usage: LargeEscapementsTest [<characters> ...]

	Each size is tried with every GetEscapements() variant, for a string of
	'x' and for one of a two byte UTF-8 character, in a thread of its own; a call that does not return within 10 seconds counts as a hang, and
	the test exits right away since the application's link is then unusable.
*/


#include <Application.h>
#include <Font.h>
#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


struct Request {
	const char*	chars;
	int32		count;
	int			variant;
	float		width;
};


static const char* kVariantNames[] = {
	"float", "float+delta", "BPoint", "BPoint+offsets"
};


static status_t
escapements_thread(void* data)
{
	Request* request = (Request*)data;
	BFont font(be_plain_font);
	float* floats = new float[request->count];
	BPoint* points = new BPoint[request->count];
	BPoint* offsets = new BPoint[request->count];
	escapement_delta delta = { 0, 0 };

	switch (request->variant) {
		case 0:
			font.GetEscapements(request->chars, request->count, floats);
			break;
		case 1:
			font.GetEscapements(request->chars, request->count, &delta,
				floats);
			break;
		case 2:
			font.GetEscapements(request->chars, request->count, &delta,
				points);
			break;
		case 3:
			font.GetEscapements(request->chars, request->count, &delta,
				points, offsets);
			break;
	}

	float width = 0;
	for (int32 i = 0; i < request->count; i++)
		width += request->variant < 2 ? floats[i] : points[i].x;
	request->width = width * font.Size();

	delete[] floats;
	delete[] points;
	delete[] offsets;
	return B_OK;
}


int
main(int argc, char** argv)
{
	BApplication application("application/x-vnd.RenkuOS-LargeEscapementsTest");

	static const int32 kDefaultSizes[] = { 100, 1000, 2000, 4000, 8000, 20000,
		100000 };
	int32 sizeCount = argc > 1 ? argc - 1
		: (int32)(sizeof(kDefaultSizes) / sizeof(kDefaultSizes[0]));

	int failures = 0;
	for (int32 s = 0; s < sizeCount; s++) {
		int32 count = argc > 1 ? atol(argv[s + 1]) : kDefaultSizes[s];
		for (int pattern = 0; pattern < 2; pattern++) {
			// 'x', or U+00E9 (two bytes in UTF-8)
			const char* character = pattern == 0 ? "x" : "\xc3\xa9";
			size_t characterSize = strlen(character);
			char* chars = (char*)malloc(count * characterSize + 1);
			for (int32 i = 0; i < count; i++)
				memcpy(chars + i * characterSize, character, characterSize);
			chars[count * characterSize] = '\0';

			for (int variant = 0; variant < 4; variant++) {
				Request request = { chars, count, variant, 0 };
				thread_id thread = spawn_thread(escapements_thread, "escapements",
					B_NORMAL_PRIORITY, &request);
				bigtime_t start = system_time();
				resume_thread(thread);

				status_t result;
				status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
					10000000, &result);
				if (status != B_OK) {
					printf("%" B_PRId32 " chars '%s', %s: FAIL, no reply after "
						"10 s\n", count, character, kVariantNames[variant]);
					printf("%d failures (stopped at the first hang)\n",
						failures + 1);
					fflush(stdout);
					_exit(1);
				}

				// Every character has the same escapement: the total must be
				// about count times the width of one.
				BFont font(be_plain_font);
				float expected = font.StringWidth(character) * count;
				bool ok = request.width > expected * 0.99f
					&& request.width < expected * 1.01f;
				if (!ok)
					failures++;
				printf("%" B_PRId32 " chars '%s', %s: %s, %" B_PRId64 " us, "
					"width %g (expected %g)\n", count, character,
					kVariantNames[variant],
					ok ? "ok" : "FAIL", system_time() - start, request.width,
					expected);
			}
			free(chars);
		}
	}

	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

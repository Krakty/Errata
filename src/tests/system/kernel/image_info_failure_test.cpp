/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	get_image_info() and get_next_image_info() must leave the caller's
	buffer alone when they fail. The kernel used to copy its own
	uninitialised image_info out in that case: at the end of every iteration
	over a team's images, and for an image or team ID that does not exist.

	The buffer is filled with a pattern before each call and has to hold it
	afterwards. Exits 0 when every check passes.
*/


#include <stdio.h>
#include <string.h>

#include <OS.h>
#include <image.h>


static const uint8 kPattern = 0xa5;
static int sFailures;


static void
fill(image_info& info)
{
	memset(&info, kPattern, sizeof(info));
}


static bool
untouched(const image_info& info)
{
	const uint8* bytes = (const uint8*)&info;
	for (size_t i = 0; i < sizeof(info); i++) {
		if (bytes[i] != kPattern)
			return false;
	}
	return true;
}


static void
check(const char* what, status_t status, const image_info& info)
{
	bool ok = status != B_OK && untouched(info);
	printf("%s: %s (%s%s)\n", what, ok ? "passed" : "FAILED",
		strerror(status),
		untouched(info) ? "" : ", buffer was written to");
	if (!ok)
		sFailures++;
}


int
main()
{
	image_info info;

	// the end of an iteration over the team's own images
	int32 cookie = 0;
	int32 count = 0;
	status_t status;
	do {
		fill(info);
		status = get_next_image_info(B_CURRENT_TEAM, &cookie, &info);
		if (status == B_OK)
			count++;
	} while (status == B_OK);
	printf("%d image(s)\n", (int)count);
	if (count == 0) {
		printf("iteration: FAILED (no image found)\n");
		sFailures++;
	}
	check("end of iteration", status, info);

	// a cookie far beyond the end
	cookie = 1 << 20;
	fill(info);
	status = get_next_image_info(B_CURRENT_TEAM, &cookie, &info);
	check("cookie beyond the end", status, info);
	if (cookie != 1 << 20) {
		printf("cookie beyond the end: FAILED (cookie changed)\n");
		sFailures++;
	}

	// a team that does not exist
	cookie = 0;
	fill(info);
	status = get_next_image_info(0x7ffffff0, &cookie, &info);
	check("no such team", status, info);

	// an image that does not exist
	fill(info);
	status = get_image_info(0x7ffffff0, &info);
	check("no such image", status, info);
	fill(info);
	status = get_image_info(-1, &info);
	check("negative image ID", status, info);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

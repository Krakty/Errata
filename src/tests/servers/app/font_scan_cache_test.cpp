/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the app_server doesn't open all font files again when it
	starts: GlobalFontManager's scan of the font directories read every font
	file on every boot (seconds of kernel time decompressing them from their
	packages), even if none had changed.

	"--install" records the fonts the app_server knows, with their faces,
	flags and heights. After a reboot, the test checks that the app_server
	knows the same fonts, the same way, and that its font scan took less
	than a second of CPU time.
*/


#include <Application.h>
#include <Font.h>
#include <OS.h>
#include <String.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* kListPath = "/boot/home/laneD-font-scan-list.txt";
static const bigtime_t kMaxScanTime = 1000000;


static BString
font_list()
{
	BString list;
	int32 familyCount = count_font_families();
	for (int32 i = 0; i < familyCount; i++) {
		font_family family;
		uint32 familyFlags;
		if (get_font_family(i, &family, &familyFlags) != B_OK)
			continue;
		int32 styleCount = count_font_styles(family);
		for (int32 j = 0; j < styleCount; j++) {
			font_style style;
			uint16 face;
			uint32 flags;
			if (get_font_style(family, j, &style, &face, &flags) != B_OK)
				continue;
			BFont font;
			font.SetFamilyAndStyle(family, style);
			font.SetSize(12);
			font_height height;
			font.GetHeight(&height);
			BString line;
			line.SetToFormat("%s\t%s\t%#x\t%#" B_PRIx32 "\t%.3f %.3f %.3f\t"
				"%" B_PRId32 "\t%#" B_PRIx32 "\n", family, style, face,
				flags, height.ascent, height.descent, height.leading,
				font.CountTuned(), font.Flags());
			list << line;
		}
	}
	return list;
}


static bigtime_t
font_scan_time()
{
	int32 teamCookie = 0;
	team_info team;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (strstr(team.args, "app_server") == NULL)
			continue;
		int32 threadCookie = 0;
		thread_info thread;
		while (get_next_thread_info(team.team, &threadCookie, &thread)
				== B_OK) {
			if (strcmp(thread.name, "GlobalFontManager") == 0)
				return thread.user_time + thread.kernel_time;
		}
	}
	return -1;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-font-scan-cache-test");

	if (argc > 1 && strcmp(argv[1], "--install") == 0) {
		BString list = font_list();
		FILE* file = fopen(kListPath, "w");
		if (file == NULL || fputs(list.String(), file) < 0) {
			printf("FAIL: cannot write %s\n", kListPath);
			return 1;
		}
		fclose(file);
		printf("recorded the font list\n");
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "--uninstall") == 0) {
		unlink(kListPath);
		return 0;
	}

	int failures = 0;

	bigtime_t scanTime = font_scan_time();
	printf("font scan: %" B_PRIdBIGTIME " ms of CPU time\n",
		scanTime / 1000);
	if (scanTime < 0 || scanTime >= kMaxScanTime) {
		printf("FAIL: the font scan took %" B_PRIdBIGTIME " ms (at most %"
			B_PRIdBIGTIME " ms)\n", scanTime / 1000, kMaxScanTime / 1000);
		failures++;
	}

	FILE* file = fopen(kListPath, "r");
	if (file == NULL) {
		printf("FAIL: no font list recorded before the reboot\n");
		return 1;
	}
	BString before;
	char buffer[1024];
	while (fgets(buffer, sizeof(buffer), file) != NULL)
		before << buffer;
	fclose(file);

	BString after = font_list();
	int32 lines = 0;
	for (int32 i = 0; i < after.Length(); i++) {
		if (after[i] == '\n')
			lines++;
	}
	if (before != after) {
		printf("FAIL: the fonts differ from before the reboot\n");
		FILE* afterFile = fopen("/boot/home/laneD-font-scan-after.txt", "w");
		if (afterFile != NULL) {
			fputs(after.String(), afterFile);
			fclose(afterFile);
		}
		failures++;
	} else
		printf("ok: the same %" B_PRId32 " font styles as before\n", lines);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

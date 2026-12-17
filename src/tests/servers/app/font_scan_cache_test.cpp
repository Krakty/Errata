/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks the app_server's font scan cache: the app_server must not open
	all font files again when it starts (GlobalFontManager's scan read every
	font file on every boot, seconds of kernel time decompressing them from
	their packages), and must still know the fonts as they are.

	"--install" records the fonts the app_server knows, then adds a font
	(a copy of a system font under another family name) to the user's
	non-packaged fonts, waits until the app_server knows it, removes it
	again and adds another one. After a reboot, the test checks that the
	app_server knows the recorded fonts the same way (faces, flags,
	heights), knows the added font but not the removed one, and that its font
	scan took less than a second of CPU time.

	"--corrupt" truncates the cache file and restarts the app_server, which
	then has to scan all fonts, know the same ones, and write a good cache
	file again. It kills the app_server: run it in a test system only.
*/


#include <Application.h>
#include <File.h>
#include <FindDirectory.h>
#include <Font.h>
#include <Message.h>
#include <OS.h>
#include <Path.h>
#include <String.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static const char* kListPath = "/boot/home/laneD-font-scan-list.txt";
static const char* kSourceFont
	= "/boot/system/data/fonts/ttfonts/NotoMusic-Regular.ttf";
static const char* kSourceFamily = "Noto Music";
static const char* kAddedFamily = "Noto Mus1c";
static const char* kRemovedFamily = "Noto Mus2c";
static const char* kCachePath = "/boot/system/cache/app_server/font_scan";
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


//!	Returns \a list without the lines of the given families.
static BString
without_families(const BString& list, const char* family1,
	const char* family2)
{
	BString result;
	int32 start = 0;
	while (start < list.Length()) {
		int32 end = list.FindFirst('\n', start);
		if (end < 0)
			end = list.Length() - 1;
		BString line;
		list.CopyInto(line, start, end + 1 - start);
		BString prefix1(family1), prefix2(family2);
		prefix1 << '\t';
		prefix2 << '\t';
		if (!line.StartsWith(prefix1) && !line.StartsWith(prefix2))
			result << line;
		start = end + 1;
	}
	return result;
}


static bool
has_family(const char* name)
{
	update_font_families(false);
	int32 familyCount = count_font_families();
	for (int32 i = 0; i < familyCount; i++) {
		font_family family;
		if (get_font_family(i, &family) == B_OK && strcmp(family, name) == 0)
			return true;
	}
	return false;
}


static bool
wait_for_family(const char* name, bool present, bigtime_t timeout)
{
	bigtime_t start = system_time();
	while (has_family(name) != present) {
		if (system_time() - start > timeout)
			return false;
		snooze(100000);
	}
	return true;
}


static BString
user_font_path(const char* family)
{
	BPath path;
	find_directory(B_USER_NONPACKAGED_FONTS_DIRECTORY, &path, true);
	BString result(path.Path());
	result << "/laneD-" << (strcmp(family, kAddedFamily) == 0
		? "added" : "removed") << ".ttf";
	return result;
}


static void
replace_all(char* data, size_t size, const char* from, const char* to,
	size_t length, int& count)
{
	for (size_t i = 0; i + length <= size; i++) {
		if (memcmp(data + i, from, length) == 0) {
			memcpy(data + i, to, length);
			count++;
		}
	}
}


/*!	Writes a copy of the source font whose family is named \a family (the
	same length as the source's): FreeType doesn't check table checksums.
*/
static bool
write_font(const char* family)
{
	FILE* source = fopen(kSourceFont, "rb");
	if (source == NULL)
		return false;
	fseek(source, 0, SEEK_END);
	size_t size = ftell(source);
	fseek(source, 0, SEEK_SET);
	char* data = (char*)malloc(size);
	if (data == NULL || fread(data, 1, size, source) != size) {
		fclose(source);
		free(data);
		return false;
	}
	fclose(source);

	size_t length = strlen(kSourceFamily);
	int count = 0;
	replace_all(data, size, kSourceFamily, family, length, count);
	// and in UTF-16 (big endian)
	char from[64], to[64];
	for (size_t i = 0; i < length; i++) {
		from[i * 2] = 0;
		from[i * 2 + 1] = kSourceFamily[i];
		to[i * 2] = 0;
		to[i * 2 + 1] = family[i];
	}
	replace_all(data, size, from, to, length * 2, count);

	// written elsewhere first, so that the font appears in one piece
	BString path = user_font_path(family);
	BString temporaryPath("/boot/home/laneD-font.tmp");
	FILE* target = fopen(temporaryPath.String(), "wb");
	bool written = target != NULL && fwrite(data, 1, size, target) == size;
	if (target != NULL)
		fclose(target);
	free(data);
	if (!written || count == 0)
		return false;
	return rename(temporaryPath.String(), path.String()) == 0;
}


static team_id
app_server_team()
{
	int32 cookie = 0;
	team_info team;
	while (get_next_team_info(&cookie, &team) == B_OK) {
		if (strstr(team.args, "servers/app_server") != NULL)
			return team.team;
	}
	return -1;
}


static bigtime_t
font_scan_time()
{
	team_id team = app_server_team();
	int32 cookie = 0;
	thread_info thread;
	while (get_next_thread_info(team, &cookie, &thread) == B_OK) {
		if (strcmp(thread.name, "GlobalFontManager") == 0)
			return thread.user_time + thread.kernel_time;
	}
	return -1;
}


static bool
write_file(const char* path, const BString& contents)
{
	FILE* file = fopen(path, "w");
	if (file == NULL)
		return false;
	bool written = fputs(contents.String(), file) >= 0;
	fclose(file);
	return written;
}


static BString
read_file(const char* path)
{
	BString contents;
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return contents;
	char buffer[1024];
	while (fgets(buffer, sizeof(buffer), file) != NULL)
		contents << buffer;
	fclose(file);
	return contents;
}


static int
install()
{
	unlink(user_font_path(kAddedFamily).String());
	unlink(user_font_path(kRemovedFamily).String());
	if (!wait_for_family(kAddedFamily, false, 10000000)
		|| !wait_for_family(kRemovedFamily, false, 10000000)) {
		printf("FAIL: the test fonts of an earlier run are still there\n");
		return 1;
	}

	if (!write_file(kListPath, font_list())) {
		printf("FAIL: cannot write %s\n", kListPath);
		return 1;
	}

	// a font the cache learns about, removed before the reboot
	if (!write_font(kRemovedFamily)) {
		printf("FAIL: cannot write the font to remove\n");
		return 1;
	}
	if (!wait_for_family(kRemovedFamily, true, 10000000)) {
		printf("FAIL: the app_server doesn't know the added font\n");
		return 1;
	}
	snooze(2000000);
	unlink(user_font_path(kRemovedFamily).String());

	// and one added right before it
	if (!write_font(kAddedFamily)) {
		printf("FAIL: cannot write the font to add\n");
		return 1;
	}
	printf("recorded the font list, added and removed fonts\n");
	return 0;
}


static int
check_after_reboot()
{
	int failures = 0;

	bigtime_t scanTime = font_scan_time();
	printf("font scan: %" B_PRIdBIGTIME " ms of CPU time\n",
		scanTime / 1000);
	if (scanTime < 0 || scanTime >= kMaxScanTime) {
		printf("FAIL: the font scan took %" B_PRIdBIGTIME " ms (at most %"
			B_PRIdBIGTIME " ms)\n", scanTime / 1000, kMaxScanTime / 1000);
		failures++;
	}

	BString before = read_file(kListPath);
	if (before.IsEmpty()) {
		printf("FAIL: no font list recorded before the reboot\n");
		return 1;
	}

	BString after = font_list();
	BString known = without_families(after, kAddedFamily, kRemovedFamily);
	if (known != before) {
		printf("FAIL: the fonts differ from before the reboot\n");
		write_file("/boot/home/laneD-font-scan-after.txt", after);
		failures++;
	} else
		printf("ok: the same font styles as before the reboot\n");

	if (!has_family(kAddedFamily)) {
		printf("FAIL: the font added before the reboot is missing\n");
		failures++;
	} else
		printf("ok: the font added before the reboot is there\n");
	if (has_family(kRemovedFamily)) {
		printf("FAIL: the font removed before the reboot is still there\n");
		failures++;
	} else
		printf("ok: the font removed before the reboot is gone\n");

	return failures;
}


static int
check_corrupt_cache(const char* self)
{
	struct stat stat;
	if (::stat(kCachePath, &stat) != 0 || stat.st_size == 0) {
		printf("FAIL: there is no font scan cache\n");
		return 1;
	}
	BString command;
	command.SetToFormat("%s --list > /boot/home/laneD-font-list-1.txt",
		self);
	if (system(command.String()) != 0) {
		printf("FAIL: cannot list the fonts\n");
		return 1;
	}

	// cut the cache file in half, and restart the app_server
	if (truncate(kCachePath, stat.st_size / 2) != 0) {
		printf("FAIL: cannot truncate the cache\n");
		return 1;
	}
	team_id old = app_server_team();
	kill(old, SIGKILL);
	team_id restarted = -1;
	for (int i = 0; i < 300 && restarted < 0; i++) {
		snooze(100000);
		team_id team = app_server_team();
		if (team >= 0 && team != old)
			restarted = team;
	}
	if (restarted < 0) {
		printf("FAIL: the app_server was not restarted\n");
		return 1;
	}
	snooze(15000000);
	if (app_server_team() != restarted) {
		printf("FAIL: the app_server with a truncated cache didn't stay up "
			"(team %" B_PRId32 ", now %" B_PRId32 ")\n", restarted,
			app_server_team());
		return 1;
	}
	printf("ok: the app_server stays up with a truncated cache\n");

	int failures = 0;
	command.SetToFormat("%s --list > /boot/home/laneD-font-list-2.txt",
		self);
	if (system(command.String()) != 0
		|| read_file("/boot/home/laneD-font-list-1.txt")
			!= read_file("/boot/home/laneD-font-list-2.txt")) {
		printf("FAIL: the fonts differ after the restart\n");
		failures++;
	} else
		printf("ok: the same fonts after the restart\n");

	BFile file(kCachePath, B_READ_ONLY);
	BMessage cache;
	off_t size = 0;
	file.GetSize(&size);
	if (file.InitCheck() != B_OK || cache.Unflatten(&file) != B_OK
		|| size < stat.st_size / 2 || !cache.HasMessage("file")) {
		printf("FAIL: the cache was not written again\n");
		failures++;
	} else {
		printf("ok: the cache was written again (%" B_PRIdOFF " bytes)\n",
			size);
	}
	return failures;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char* mode = argc > 1 ? argv[1] : "";

	if (strcmp(mode, "--corrupt") == 0) {
		// without a BApplication: this kills the app_server
		int failures = check_corrupt_cache(argv[0]);
		printf("%s\n", failures == 0 ? "PASS" : "FAIL");
		return failures == 0 ? 0 : 1;
	}

	BApplication app("application/x-vnd.RenkuOS-font-scan-cache-test");

	if (strcmp(mode, "--list") == 0) {
		fputs(font_list().String(), stdout);
		return 0;
	}
	if (strcmp(mode, "--install") == 0)
		return install();
	if (strcmp(mode, "--uninstall") == 0) {
		unlink(user_font_path(kAddedFamily).String());
		unlink(user_font_path(kRemovedFamily).String());
		unlink(kListPath);
		return 0;
	}

	int failures = check_after_reboot();
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

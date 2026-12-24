/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Saving the lists of recent documents, folders and applications to a
	volume that is full.

	The registrar writes the lists to a new file and renames it over the
	old one. It did so without looking at whether the writes had worked, so
	a save that ran out of space could replace the good file by a part of
	it.

	recent_lists_full_volume_test DIRECTORY
	DIRECTORY is on a small volume the test may fill (see
	recent_lists_full_volume_test.sh, which makes one). The test adds 60
	documents with long names to the recent documents (of the user it runs
	as: they stay there), has the registrar save its lists to a file in
	DIRECTORY, then fills the volume, leaves between 1 and 24 kB free, and
	has the lists saved again each time. Whatever happens to a save, the
	file has to hold all of the lists afterwards, and no ".new" file may be
	left.
	Exits with 0 on success, 1 on failure, 2 if the test could not run.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include <Application.h>
#include <Entry.h>
#include <Path.h>
#include <Roster.h>
#include <String.h>

#include <RosterPrivate.h>


static const int kDocuments = 60;
static const char* const kSignature
	= "application/x-vnd.Errata-recent-lists-full-volume-test";


static std::string
read_file(const char* path)
{
	std::string content;
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return content;
	char buffer[4096];
	size_t bytes;
	while ((bytes = fread(buffer, 1, sizeof(buffer), file)) > 0)
		content.append(buffer, bytes);
	fclose(file);
	return content;
}


static BString
document_name(int index)
{
	BString name;
	name.SetToFormat("recent-lists-test-%02d-", index);
	name.Append('x', 200);
	return name;
}


/*!	Whether \a content has all of what the registrar saves: every document
	of this test, and the section of the applications after them, with the
	empty line that ends it.
*/
static bool
is_complete(const std::string& content, std::string& missing)
{
	for (int i = 0; i < kDocuments; i++) {
		if (content.find(document_name(i).String()) == std::string::npos) {
			missing = document_name(i).String();
			missing.resize(22);
			return false;
		}
	}
	size_t apps = content.find("# Recent applications\n");
	if (apps == std::string::npos) {
		missing = "the applications";
		return false;
	}
	if (content.size() < 2 || content.compare(content.size() - 2, 2, "\n\n")
			!= 0) {
		missing = "the end";
		return false;
	}
	return true;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s DIRECTORY\n", argv[0]);
		return 2;
	}
	BApplication app(kSignature);

	BPath settings(argv[1], "RosterSettings");
	BPath temporary(argv[1], "RosterSettings.new");
	BPath filler(argv[1], "filler");
	BPath documents(argv[1], "documents");
	mkdir(documents.Path(), 0755);

	for (int i = 0; i < kDocuments; i++) {
		BPath path(documents.Path(), document_name(i).String());
		close(open(path.Path(), O_CREAT | O_WRONLY, 0644));
		entry_ref ref;
		if (get_ref_for_path(path.Path(), &ref) != B_OK) {
			fprintf(stderr, "no entry_ref for %s\n", path.Path());
			return 2;
		}
		be_roster->AddToRecentDocuments(&ref, kSignature);
	}

	BRoster::Private rosterPrivate;
	rosterPrivate.SaveRecentLists(settings.Path());
	std::string good = read_file(settings.Path());
	std::string missing;
	if (!is_complete(good, missing)) {
		fprintf(stderr, "the lists saved to an empty volume (%d bytes) lack "
			"%s\n", (int)good.size(), missing.c_str());
		return 2;
	}
	printf("saved with space: %d bytes\n", (int)good.size());

	// fill the volume
	int fd = open(filler.Path(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0)
		return 2;
	static char block[65536];
	memset(block, 'f', sizeof(block));
	off_t filled = 0;
	for (size_t chunk = sizeof(block); chunk > 0;) {
		ssize_t written = write(fd, block, chunk);
		if (written > 0)
			filled += written;
		else
			chunk /= 2;
	}
	fsync(fd);
	printf("filled the volume with %" B_PRIdOFF " bytes\n", filled);

	int failures = 0;
	static const int kFree[] = {0, 1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24};
	for (size_t i = 0; i < sizeof(kFree) / sizeof(kFree[0]); i++) {
		// leave that many kB free
		if (ftruncate(fd, filled - kFree[i] * 1024) != 0) {
			fprintf(stderr, "ftruncate: %s\n", strerror(errno));
			return 2;
		}
		fsync(fd);

		rosterPrivate.SaveRecentLists(settings.Path());

		std::string content = read_file(settings.Path());
		bool complete = is_complete(content, missing);
		struct stat st;
		bool leftover = stat(temporary.Path(), &st) == 0;
		printf("%s %2d kB free: the file has %d bytes%s%s%s\n",
			complete && !leftover ? "ok  " : "FAIL", kFree[i],
			(int)content.size(), complete ? "" : ", lacks ",
			complete ? "" : missing.c_str(),
			leftover ? ", RosterSettings.new was left" : "");
		if (!complete || leftover)
			failures++;
		if (!complete) {
			// put the good one back for the next round
			unlink(settings.Path());
			ftruncate(fd, 0);
			FILE* file = fopen(settings.Path(), "w");
			if (file != NULL) {
				fwrite(good.data(), 1, good.size(), file);
				fclose(file);
			}
			ftruncate(fd, filled - (off_t)good.size() - 16384);
			for (size_t chunk = 4096; chunk > 0;) {
				if (write(fd, block, chunk) <= 0)
					chunk /= 2;
			}
			struct stat fillerStat;
			if (fstat(fd, &fillerStat) == 0)
				filled = fillerStat.st_size;
		}
	}
	close(fd);
	unlink(filler.Path());

	printf(failures == 0 ? "PASS\n" : "FAIL: %d saves left a file that is "
		"not complete\n", failures);
	return failures == 0 ? 0 : 1;
}

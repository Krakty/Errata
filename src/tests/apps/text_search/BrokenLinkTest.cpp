/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * With "Follow symbolic links" on, TextSearch stopped searching a folder at
 * its first broken symbolic link: BDirectory::GetNextEntry() with traverse
 * returns the error of resolving the link, and the iterator took that for
 * the end of the folder.
 *
 * The test lists a folder through TextSearch's InitialIterator with links
 * followed and checks that the files after a broken link are found, in the
 * top folder and in a subfolder.
 */


#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <set>
#include <string>

#include <Entry.h>
#include <String.h>

#include "InitialIterator.h"
#include "Model.h"


static BString sBase;


static BString
P(const char* name)
{
	BString path(sBase);
	path << name;
	return path;
}


static void
write_file(const BString& path)
{
	FILE* file = fopen(path.String(), "w");
	fputs("size_t\n", file);
	fclose(file);
}


int
main()
{
	char dir[] = "/tmp/text_search_links_XXXXXX";
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 2;
	}
	// /tmp is a link: the iterator lists resolved paths
	char resolved[PATH_MAX];
	if (realpath(dir, resolved) == NULL) {
		perror("realpath");
		return 2;
	}
	sBase = resolved;
	// BFS lists a folder's entries sorted by name: the broken links come
	// first.
	symlink("does-not-exist", (P("/a_broken")).String());
	write_file(P("/b_file.txt"));
	symlink("b_file.txt", (P("/c_link.txt")).String());
	mkdir((P("/d_sub")).String(), 0755);
	symlink("../nowhere", (P("/d_sub/a_broken")).String());
	write_file(P("/d_sub/b_file.txt"));

	Model model;
	model.fRecurseLinks = true;
	model.fTextOnly = false;
	get_ref_for_path(dir, &model.fDirectory);

	InitialIterator iterator(&model);
	std::set<std::string> found;
	char name[B_PATH_NAME_LENGTH];
	while (iterator.GetNextName(name))
		found.insert(name);

	const char* expected[] = { "/b_file.txt", "/c_link.txt",
		"/d_sub/b_file.txt" };
	int failures = 0;
	for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
		BString path = P(expected[i]);
		// a followed link is listed by its target's path
		if (strcmp(expected[i], "/c_link.txt") == 0)
			path = P("/b_file.txt");
		bool ok = found.find(path.String()) != found.end();
		printf("%s: %s\n", ok ? "ok" : "FAIL: not found", expected[i]);
		if (!ok)
			failures++;
	}
	printf("%d entries found\n", (int)found.size());

	unlink((P("/d_sub/a_broken")).String());
	unlink((P("/d_sub/b_file.txt")).String());
	rmdir((P("/d_sub")).String());
	unlink((P("/a_broken")).String());
	unlink((P("/b_file.txt")).String());
	unlink((P("/c_link.txt")).String());
	rmdir(dir);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

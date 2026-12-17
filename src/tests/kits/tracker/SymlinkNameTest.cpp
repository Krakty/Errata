/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #19336: Tracker showed a symbolic link
	to a folder with a localized name (such as the Desktop or home folder)
	under the target's localized name, not under the link's own name.

	Usage: SymlinkNameTest <empty scratch dir>
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Entry.h>
#include <FindDirectory.h>
#include <Path.h>
#include <String.h>

#include "Model.h"


using namespace BPrivate;

namespace BPrivate {
	extern bool gLocalizedNamePreferred;
}


static int sFailures = 0;


static void
check_name(const BString& dir, const char* link, const char* target,
	const char* expected)
{
	BString path(dir);
	path << "/" << link;
	if (symlink(target, path.String()) != 0) {
		fprintf(stderr, "cannot create %s\n", path.String());
		sFailures++;
		return;
	}

	BEntry entry(path.String());
	Model model(&entry, true);
	const char* name = model.Name();
	bool ok = strcmp(name, expected) == 0;
	printf("  %s: link \"%s\" -> %s shows \"%s\" (expected \"%s\")\n",
		ok ? "ok  " : "FAIL", link, target, name, expected);
	if (!ok)
		sFailures++;
}


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "Usage: %s <empty scratch dir>\n", argv[0]);
		return 2;
	}
	BApplication app("application/x-vnd.RenkuOS-SymlinkNameTest");
	gLocalizedNamePreferred = true;

	BPath home;
	BPath desktop;
	find_directory(B_USER_DIRECTORY, &home);
	find_directory(B_DESKTOP_DIRECTORY, &desktop);
	BString dir(argv[1]);

	// Links with their own names keep them.
	check_name(dir, "MyDesk", desktop.Path(), "MyDesk");
	check_name(dir, "MyHome", home.Path(), "MyHome");
	// A plain folder target without a localized name.
	check_name(dir, "MyTmp", "/boot/system", "MyTmp");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

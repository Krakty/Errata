// SPDX-License-Identifier: MIT
// setcomp: sets a bool or int8 in app_server's appearance settings.
// usage: setcomp <name> bool <0|1> | setcomp <name> int8 <n> | setcomp -l
#include <File.h>
#include <FindDirectory.h>
#include <Message.h>
#include <Path.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char** argv)
{
	BPath path;
	find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	path.Append("system/app_server/appearance");
	BMessage settings;
	BFile file(path.Path(), B_READ_ONLY);
	if (file.InitCheck() == B_OK)
		settings.Unflatten(&file);
	if (argc < 4) { settings.PrintToStream(); return 0; }
	if (!strcmp(argv[2], "bool")) {
		settings.RemoveName(argv[1]);
		settings.AddBool(argv[1], atoi(argv[3]) != 0);
	} else {
		settings.RemoveName(argv[1]);
		settings.AddInt8(argv[1], atoi(argv[3]));
	}
	BFile out(path.Path(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	return settings.Flatten(&out) == B_OK ? 0 : 1;
}

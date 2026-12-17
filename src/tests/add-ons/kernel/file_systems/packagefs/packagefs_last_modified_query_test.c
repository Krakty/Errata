/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Queries packagefs for nodes by their modification time: an "==" query
	for the time stat() reports must find the node, as a range query does.
	On 64 bit systems the last_modified index declared int32 keys but held
	time_t ones, so an "==" query found nothing. And with many nodes of the
	same time, the index started a query in the middle of them, so both
	missed nodes, mostly directories shared by several packages.

	Usage: packagefs_last_modified_query_test [path...]
	The paths must be on packagefs volumes; by default some in /boot/system.
	Directories are checked with the entries in them.
*/


#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <fs_query.h>


static int
query_finds(const struct stat* st, const char* predicate)
{
	DIR* query = fs_open_query(st->st_dev, predicate, 0);
	if (query == NULL) {
		fprintf(stderr, "fs_open_query(%s): %s\n", predicate, strerror(errno));
		return 0;
	}

	int found = 0;
	struct dirent* entry;
	while ((entry = fs_read_query(query)) != NULL) {
		if (entry->d_ino == st->st_ino)
			found = 1;
	}
	fs_close_query(query);
	return found;
}


static int sChecked;


static int
check(const char* path)
{
	struct stat st;
	if (stat(path, &st) != 0) {
		perror(path);
		return 1;
	}
	sChecked++;

	char predicate[128];
	snprintf(predicate, sizeof(predicate), "last_modified==%ld",
		(long)st.st_mtime);
	int equal = query_finds(&st, predicate);
	snprintf(predicate, sizeof(predicate),
		"(last_modified>=%ld)&&(last_modified<=%ld)", (long)st.st_mtime,
		(long)st.st_mtime);
	int range = query_finds(&st, predicate);

	if (!equal || !range) {
		printf("%s (%ld): \"==\" %s, range %s\n", path, (long)st.st_mtime,
			equal ? "finds it" : "does not find it",
			range ? "finds it" : "does not find it");
		return 1;
	}
	return 0;
}


int
main(int argc, char** argv)
{
	static const char* kDefaultPaths[] = {
		"/boot/system/apps",
		"/boot/system/data",
		"/boot/system/lib/libbe.so",
		"/boot/system/servers/app_server"
	};
	const char** paths = kDefaultPaths;
	int count = sizeof(kDefaultPaths) / sizeof(kDefaultPaths[0]);
	if (argc > 1) {
		paths = (const char**)argv + 1;
		count = argc - 1;
	}

	int failures = 0;
	for (int i = 0; i < count; i++) {
		failures += check(paths[i]);

		DIR* dir = opendir(paths[i]);
		if (dir == NULL)
			continue;
		struct dirent* entry;
		while ((entry = readdir(dir)) != NULL) {
			if (strcmp(entry->d_name, ".") == 0
				|| strcmp(entry->d_name, "..") == 0) {
				continue;
			}
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "%s/%s", paths[i], entry->d_name);
			failures += check(path);
		}
		closedir(dir);
	}

	if (failures != 0) {
		printf("FAIL: %d of %d nodes\n", failures, sChecked);
		return 1;
	}
	printf("PASS: %d nodes\n", sChecked);
	return 0;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a packagefs directory stays in the last_modified index under
	its modification time while packages that share it are activated and
	deactivated.

	Three packages, A, B and C, have the directory data/renku_mtime_test, with
	the modification times 2020, 2019 and 2035. A is activated, then B, which
	adds an entry (the directory now reports the time of that change), then C,
	whose directory takes over and gives it C's time. The last_modified index
	must then have the directory after its entries, a query for that time
	must find it, and once the packages are removed again, the
	last_modified index must have as many entries as the name index. Before
	the fix, the index looked for the directory under the wrong time and could
	not remove it, so the freed directory stayed in the index, which panics
	("General Protection Exception" in LastModifiedIndex::NodeChanged) on a
	later change near it.

	Usage: packagefs_dir_mtime_index_test [rounds]
	Installs into ~/config/packages, so the home volume must be writable.
*/


#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <fs_index.h>
#include <fs_query.h>


static char sWork[1024];
static char sPackages[1024];
static char sDirectory[1024];


static int
run(const char* command)
{
	int status = system(command);
	if (status != 0)
		fprintf(stderr, "command failed (%d): %s\n", status, command);
	return status;
}


/*!	Package "f" fills the index with 400 files dated 2021 to 2034, around and
	between the directory's times, so that a lookup under a wrong time takes
	a path that does not pass the directory.
*/
static int
make_filler_package(void)
{
	char command[4096];
	snprintf(command, sizeof(command),
		"set -e; d=%s/f; rm -rf $d; mkdir -p $d/data/renku_mtime_filler;"
		" i=0; while [ $i -lt 400 ]; do"
		" y=$((2021 + i %% 14)); m=$((1 + i / 14 %% 12));"
		" f=$d/data/renku_mtime_filler/$i; echo $i > $f;"
		" touch -t $(printf '%%04d%%02d151200' $y $m) $f; i=$((i + 1)); done;"
		" printf 'name\trenku_mtime_test_f\nversion\t1-1\narchitecture\tany\n"
		"summary\t\"packagefs index test\"\ndescription\t\"packagefs index"
		" test\"\npackager\t\"RenkuOS\"\nvendor\t\"RenkuOS\"\ncopyrights\t"
		"\"2026 RenkuOS\"\nlicenses\t\"MIT\"\nprovides {\n\trenku_mtime_test_f"
		" = 1-1\n}\n' > $d/.PackageInfo;"
		" package create -q -C $d %s/renku_mtime_test_f-1-1-any.hpkg",
		sWork, sWork);
	return run(command);
}


static int
make_package(const char* name, const char* stamp)
{
	char command[4096];
	snprintf(command, sizeof(command),
		"set -e; d=%s/%s; rm -rf $d; mkdir -p $d/data/renku_mtime_test;"
		" echo %s > $d/data/renku_mtime_test/%s;"
		" printf 'name\trenku_mtime_test_%s\nversion\t1-1\narchitecture\tany\n"
		"summary\t\"packagefs index test\"\ndescription\t\"packagefs index"
		" test\"\npackager\t\"RenkuOS\"\nvendor\t\"RenkuOS\"\ncopyrights\t"
		"\"2026 RenkuOS\"\nlicenses\t\"MIT\"\nprovides {\n\trenku_mtime_test_%s"
		" = 1-1\n}\n' > $d/.PackageInfo;"
		" touch -t %s $d/data/renku_mtime_test $d/data;"
		" package create -q -C $d %s/renku_mtime_test_%s-1-1-any.hpkg",
		sWork, name, name, name, name, name, stamp, sWork, name);
	return run(command);
}


static int
wait_for(const char* name, int present)
{
	char path[1100];
	snprintf(path, sizeof(path), "%s/%s", sDirectory, name);
	for (int i = 0; i < 3000; i++) {
			// package_daemon sometimes takes minutes to act
		struct stat st;
		if ((stat(path, &st) == 0) == present)
			return 0;
		usleep(100000);
	}
	fprintf(stderr, "%s did not %s\n", path, present ? "appear" : "go away");
	return -1;
}


static int
activate(const char* name)
{
	char command[4096];
	snprintf(command, sizeof(command),
		"cp %s/renku_mtime_test_%s-1-1-any.hpkg %s/", sWork, name, sPackages);
	if (run(command) != 0)
		return -1;
	return wait_for(name, 1);
}


/*!	Returns the number of nodes in the last_modified index minus the number
	in the name index. Every node is in both, so it must be 0; a node that
	the last_modified index failed to remove (and that is freed) adds one.
*/
static long
index_difference(dev_t device)
{
	struct index_info lastModified, name;
	if (fs_stat_index(device, "last_modified", &lastModified) != 0
		|| fs_stat_index(device, "name", &name) != 0) {
		perror("fs_stat_index");
		return -1000000;
	}
	return (long)(lastModified.size - name.size);
}


/*!	Returns 1 if a query for the directory's modification time finds it. */
static int
query_finds_directory(const struct stat* st)
{
	// An "==" query on packagefs' last_modified does not find anything
	// (its key is a time_t, the query gives an int32), so ask for a range.
	char predicate[128];
	snprintf(predicate, sizeof(predicate),
		"(last_modified>=%ld)&&(last_modified<=%ld)", (long)st->st_mtime,
		(long)st->st_mtime);
	DIR* query = fs_open_query(st->st_dev, predicate, 0);
	if (query == NULL) {
		fprintf(stderr, "fs_open_query(%s): %s\n", predicate, strerror(errno));
		return -1;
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


/*!	Walks the last_modified index in its order and checks that the nodes in
	~/config, ~/config/data and the test's directories come in the order of
	their modification times. The index keeps a node in place when its time
	changes until it is told; a node that was not moved sits among nodes of
	another time, and lookups that pass it go astray, so that removing a node
	can fail and leave it in the index after it is freed. Returns the number
	of entries out of order.
*/
static int
index_out_of_order(const char* home, dev_t device)
{
	static const char* kDirectories[] = {
		"config", "config/data", "config/data/renku_mtime_test",
		"config/data/renku_mtime_filler"
	};
	const int kDirectoryCount = sizeof(kDirectories) / sizeof(kDirectories[0]);
	ino_t directoryNodes[4];
	for (int i = 0; i < kDirectoryCount; i++) {
		char path[1100];
		struct stat st;
		snprintf(path, sizeof(path), "%s/%s", home, kDirectories[i]);
		directoryNodes[i] = stat(path, &st) == 0 ? st.st_ino : -1;
	}

	DIR* query = fs_open_query(device, "last_modified>=0", 0);
	if (query == NULL) {
		perror("fs_open_query");
		return 1;
	}

	int outOfOrder = 0;
	time_t previous = 0;
	char previousPath[1100] = "";
	struct dirent* entry;
	while ((entry = fs_read_query(query)) != NULL) {
		int parent = -1;
		for (int i = 0; i < kDirectoryCount; i++) {
			if (entry->d_pino == directoryNodes[i])
				parent = i;
		}
		if (parent < 0)
			continue;

		char path[1100];
		snprintf(path, sizeof(path), "%s/%s/%s", home, kDirectories[parent],
			entry->d_name);
		struct stat st;
		if (stat(path, &st) != 0 || st.st_ino != entry->d_ino)
			continue;
		if (st.st_mtime < previous) {
			printf("  index order: %s (%ld) after %s (%ld)\n", path,
				(long)st.st_mtime, previousPath, (long)previous);
			outOfOrder++;
		}
		previous = st.st_mtime;
		strlcpy(previousPath, path, sizeof(previousPath));
	}
	fs_close_query(query);
	return outOfOrder;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int rounds = argc > 1 ? atoi(argv[1]) : 3;
	const char* home = getenv("HOME");
	if (home == NULL)
		home = "/boot/home";

	snprintf(sWork, sizeof(sWork), "%s/renku_mtime_test_work", home);
	snprintf(sPackages, sizeof(sPackages), "%s/config/packages", home);
	snprintf(sDirectory, sizeof(sDirectory),
		"%s/config/data/renku_mtime_test", home);

	char command[2048];
	snprintf(command, sizeof(command),
		"rm -f %s/renku_mtime_test_*.hpkg", sPackages);
	run(command);
	if (wait_for("", 0) != 0)
		return 1;

	if (make_package("a", "202001010000") != 0
		|| make_package("b", "201901010000") != 0
		|| make_package("c", "203501010000") != 0
		|| make_filler_package() != 0)
		return 1;

	{
		char filler[4096];
		snprintf(filler, sizeof(filler),
			"cp %s/renku_mtime_test_f-1-1-any.hpkg %s/", sWork, sPackages);
		if (run(filler) != 0)
			return 1;
		snprintf(filler, sizeof(filler), "%s/config/data/renku_mtime_filler/399",
			home);
		struct stat st;
		int i = 0;
		while (stat(filler, &st) != 0 && i++ < 300)
			usleep(100000);
	}

	struct stat volume;
	snprintf(command, sizeof(command), "%s/config", home);
	if (stat(command, &volume) != 0) {
		perror(command);
		return 1;
	}
	snprintf(command, sizeof(command),
		"rm -f %s/renku_mtime_test_[abc]-*.hpkg", sPackages);

	int failures = 0;
	long startDifference = index_difference(volume.st_dev);
	printf("last_modified minus name index entries at start: %ld\n",
		startDifference);
	for (int round = 1; round <= rounds; round++) {
		if (activate("a") != 0)
			return 1;
		sleep(1);
		if (activate("b") != 0)
			return 1;
		sleep(1);
		if (activate("c") != 0)
			return 1;

		struct stat st;
		if (stat(sDirectory, &st) != 0) {
			perror(sDirectory);
			return 1;
		}
		int found = query_finds_directory(&st);
		printf("round %d: directory time %ld, last_modified query %s\n",
			round, (long)st.st_mtime,
			found == 1 ? "finds it" : "does not find it");
		if (found != 1)
			failures++;
		int outOfOrder = index_out_of_order(home, st.st_dev);
		printf("round %d: %d entries out of order in the last_modified"
			" index\n", round, outOfOrder);
		failures += outOfOrder;

		run(command);
		if (wait_for("", 0) != 0)
			return 1;

		long difference = index_difference(volume.st_dev);
		printf("round %d: after removal, last_modified minus name index"
			" entries: %ld\n", round, difference);
		if (difference != startDifference)
			failures++;
	}

	snprintf(command, sizeof(command),
		"rm -f %s/renku_mtime_test_*.hpkg", sPackages);
	run(command);

	if (failures != 0) {
		printf("FAIL: %d failed checks in %d rounds\n", failures, rounds);
		return 1;
	}
	printf("PASS: %d rounds\n", rounds);
	return 0;
}

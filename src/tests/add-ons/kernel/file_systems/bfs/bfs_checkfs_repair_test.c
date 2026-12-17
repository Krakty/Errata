/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * bfs_checkfs_repair_test: damages a BFS image with bfs_corrupt, runs
 * checkfs on it to repair it, and checks that a second checkfs finds
 * nothing and that the files that were intact still are.
 *
 * Cases:
 *   stale: a directory entry points to the inode of another file, as an
 *     entry left over after its inode was freed and reused would (#13414).
 *     checkfs found "names don't match" and "has blocks already set", and
 *     its repair renamed the inode back and forth, never removing the entry.
 *     The repair has to put file_a, which lost its entry, back.
 *   rename: the inode's name differs from its only entry. checkfs renames
 *     the inode.
 *   btree: the B+tree of directory d is broken, so d cannot be opened.
 *     checkfs removed d's entry and freed d and the files in it. The repair
 *     has to keep d and its files, with their inodes.
 *   lost: the inode of d is broken. Its files have to end up in
 *     lost+found, with their inodes.
 *   shared: file_b's first run is file_a's. checkfs reported "blocks already
 *     set" and repaired nothing, so writing one file changed the other. The
 *     repair has to give file_b a copy of its own (of file_a's data, as
 *     file_b's own blocks are lost), and free file_b's old blocks.
 *   badrun: the second run of file_a points past the end of the volume.
 *     checkfs reported it and repaired nothing. The repair has to end file_a
 *     before that run, keeping its first part.
 *
 * usage: bfs_checkfs_repair_test [<bfs_corrupt>] [case]
 *   <bfs_corrupt> defaults to "bfs_corrupt" in the directory of this test.
 *   Needs to run as root (diskimage, mkfs, mount). Exit status 0: PASS.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static const char* sCorrupt;
static char sDir[1024];
static char sImage[1100];
static char sMount[1100];
static char sDevice[256];


static int
run(const char* format, ...) __attribute__((format(printf, 1, 2)));

static int
run(const char* format, ...)
{
	char command[4096];
	va_list args;
	va_start(args, format);
	vsnprintf(command, sizeof(command), format, args);
	va_end(args);
	return system(command);
}


/*!	Runs a command and returns its first output line in \a line. */
static int
output(char* line, size_t size, const char* command)
{
	FILE* pipe = popen(command, "r");
	if (pipe == NULL)
		return -1;
	line[0] = '\0';
	if (fgets(line, size, pipe) != NULL)
		line[strcspn(line, "\n")] = '\0';
	return pclose(pipe);
}


static const char* sFileDir = "d";


static ino_t
inode_of(const char* name)
{
	char path[1200];
	snprintf(path, sizeof(path), "%s/%s/%s", sMount, sFileDir, name);
	struct stat st;
	return stat(path, &st) == 0 ? st.st_ino : -1;
}


/*!	Counts the lines of checkfs -c that report a problem with a node. */
static int
check_only(const char* when)
{
	char command[1300];
	snprintf(command, sizeof(command),
		"checkfs -c %s 2>&1 | grep -c 'inode = '", sMount);
	char line[64];
	output(line, sizeof(line), command);
	int problems = atoi(line);
	printf("  checkfs -c %s: %d problems\n", when, problems);
	return problems;
}


static int
file_holds(const char* name, char letter)
{
	char path[1200];
	snprintf(path, sizeof(path), "%s/%s/%s", sMount, sFileDir, name);
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return 0;
	int count = 0;
	int c;
	while ((c = fgetc(file)) != EOF) {
		if (c != letter && c != '\n') {
			fclose(file);
			return 0;
		}
		count++;
	}
	fclose(file);
	return count == 3000;
}


/*!	Returns the size of the file if it only holds \a letter (and newlines),
	or -1. */
static off_t
file_only_holds(const char* name, char letter)
{
	char path[1200];
	snprintf(path, sizeof(path), "%s/%s/%s", sMount, sFileDir, name);
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return -1;
	off_t count = 0;
	int c;
	while ((c = fgetc(file)) != EOF) {
		if (c != letter && c != '\n') {
			fclose(file);
			return -1;
		}
		count++;
	}
	if (ferror(file))
		count = -1;
	fclose(file);
	return count;
}


static int
test(const char* name)
{
	printf("case %s\n", name);
	snprintf(sImage, sizeof(sImage), "%s/checkfs-%s.img", sDir, name);
	snprintf(sMount, sizeof(sMount), "%s/checkfs-%s.mnt", sDir, name);

	run("diskimage unregister %s >/dev/null 2>&1", sImage);
	unlink(sImage);
	if (run("dd if=/dev/zero of=%s bs=1M count=32 2>/dev/null", sImage) != 0)
		return 1;
	char command[1300];
	snprintf(command, sizeof(command),
		"diskimage register %s | grep -o '/dev/[^ ]*raw'", sImage);
	output(sDevice, sizeof(sDevice), command);
	if (sDevice[0] == '\0') {
		printf("FAIL: diskimage register\n");
		return 1;
	}
	mkdir(sMount, 0755);
	if (run("echo yes | mkfs -t bfs %s T%s >/dev/null 2>&1", sDevice, name)
			!= 0
		|| run("mount -t bfs %s %s", sDevice, sMount) != 0
		|| run("mkdir %s/d && for f in a b c; do yes $f | head -c 3000 "
			"> %s/d/file_$f; done", sMount, sMount) != 0) {
		printf("FAIL: setting up the image\n");
		return 1;
	}
	ino_t dir;
	{
		char path[1200];
		struct stat st;
		snprintf(path, sizeof(path), "%s/d", sMount);
		stat(path, &st);
		dir = st.st_ino;
	}
	sFileDir = "d";
	ino_t a = inode_of("file_a");
	ino_t b = inode_of("file_b");
	ino_t c = inode_of("file_c");
	if (strcmp(name, "badrun") == 0) {
		// a second run for file_a, after file_b and file_c
		run("yes a | head -c 3000 >> %s/d/file_a", sMount);
	}
	run("sync; unmount %s", sMount);

	int status;
	if (strcmp(name, "stale") == 0) {
		status = run("%s %s relink %lld file_a %lld", sCorrupt, sImage,
			(long long)dir, (long long)b);
	} else if (strcmp(name, "btree") == 0) {
		status = run("%s %s btree %lld", sCorrupt, sImage, (long long)dir);
	} else if (strcmp(name, "lost") == 0) {
		status = run("%s %s badinode %lld", sCorrupt, sImage,
			(long long)dir);
	} else if (strcmp(name, "shared") == 0) {
		status = run("%s %s share %lld %lld", sCorrupt, sImage,
			(long long)a, (long long)b);
	} else if (strcmp(name, "badrun") == 0) {
		status = run("%s %s badrun %lld 1", sCorrupt, sImage, (long long)a);
	} else {
		status = run("%s %s rename %lld X", sCorrupt, sImage, (long long)a);
	}
	if (status != 0 || run("mount -t bfs %s %s", sDevice, sMount) != 0) {
		printf("FAIL: damaging the image\n");
		return 1;
	}

	int failed = 0;
	if (check_only("before the repair") == 0) {
		printf("FAIL: checkfs did not find the damage\n");
		failed = 1;
	}
	if (strcmp(name, "btree") == 0 || strcmp(name, "lost") == 0) {
		// the node that cannot be opened is reported, not the one after it
		char line[64];
		snprintf(command, sizeof(command), "checkfs -c %s 2>&1"
			" | grep -c '^d (inode = %lld), could not be opened'", sMount,
			(long long)dir);
		output(line, sizeof(line), command);
		if (atoi(line) != 1) {
			printf("FAIL: checkfs does not report d as the broken node\n");
			failed = 1;
		}
	}
	run("checkfs %s >/dev/null 2>&1", sMount);
	if (check_only("after the repair") != 0) {
		printf("FAIL: checkfs did not repair the damage\n");
		failed = 1;
	}
	if (strcmp(name, "lost") == 0)
		sFileDir = "lost+found";
	if ((strcmp(name, "shared") != 0 && !file_holds("file_b", 'b'))
		|| !file_holds("file_c", 'c')) {
		printf("FAIL: an intact file was damaged or lost\n");
		failed = 1;
	}
	if (strcmp(name, "shared") == 0) {
		// file_b has a copy of file_a's data now, and writing it leaves
		// file_a alone
		if (!file_holds("file_b", 'a')) {
			printf("FAIL: file_b does not have a copy of the shared run\n");
			failed = 1;
		}
		run("yes z | head -c 3000 | dd of=%s/d/file_b conv=notrunc "
			"2>/dev/null; sync", sMount);
		if (!file_holds("file_b", 'z')) {
			printf("FAIL: file_b cannot be written\n");
			failed = 1;
		}
	}
	if (strcmp(name, "badrun") == 0) {
		// file_a ends before its broken run, its first part intact
		off_t size = file_only_holds("file_a", 'a');
		printf("  file_a: %lld bytes left\n", (long long)size);
		if (size < 3000 || size >= 6000) {
			printf("FAIL: file_a did not keep its first run\n");
			failed = 1;
		}
	}
	if (strcmp(name, "stale") == 0) {
		if (inode_of("file_b") != b) {
			printf("FAIL: file_b lost its entry\n");
			failed = 1;
		}
	}
	if (strcmp(name, "badrun") != 0 && !file_holds("file_a", 'a')) {
		printf("FAIL: file_a is gone\n");
		failed = 1;
	}
	if (strcmp(name, "rename") != 0 && (inode_of("file_a") != a
			|| inode_of("file_b") != b || inode_of("file_c") != c)) {
		printf("FAIL: a file has another inode\n");
		failed = 1;
	}
	if (strcmp(name, "btree") == 0) {
		char path[1200];
		struct stat st;
		snprintf(path, sizeof(path), "%s/d", sMount);
		if (stat(path, &st) != 0 || st.st_ino != dir) {
			printf("FAIL: directory d is gone\n");
			failed = 1;
		}
	}
	sFileDir = "d";

	run("unmount %s; diskimage unregister %s >/dev/null", sMount, sDevice);
	unlink(sImage);
	rmdir(sMount);
	return failed;
}


int
main(int argc, char** argv)
{
	char self[1024];
	strlcpy(self, argv[0], sizeof(self));
	char* slash = strrchr(self, '/');
	if (slash != NULL)
		*slash = '\0';
	else
		strcpy(self, ".");
	char corrupt[1100];
	snprintf(corrupt, sizeof(corrupt), "%s/bfs_corrupt", self);
	sCorrupt = argc > 1 ? argv[1] : corrupt;
	if (getcwd(sDir, sizeof(sDir)) == NULL)
		return 1;

	int failed = 0;
	if (argc > 2)
		failed = test(argv[2]);
	else
		failed = test("rename") + test("stale") + test("btree")
			+ test("lost") + test("shared") + test("badrun");

	printf(failed == 0 ? "PASS\n" : "FAIL\n");
	return failed == 0 ? 0 : 1;
}

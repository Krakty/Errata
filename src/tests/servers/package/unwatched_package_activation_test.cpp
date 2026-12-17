/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Checks that package_daemon activates package files that were put into a
 * packages directory before it watched that directory, as haikuporter does
 * in its chroots: it mounts a packagefs and moves the build package into its
 * packages directory right away.
 *
 * Two cases, each in a fresh packagefs of type system (a new Root, as a
 * haikuporter chroot is):
 *
 * after-mount: the package is moved into the packages directory right after
 *   the mount. Whether that is before package_daemon watches the directory
 *   is a race; for a deterministic test, run against a package_daemon built
 *   with
 *	jam -sPACKAGE_DAEMON_TEST_DELAY_WATCHING=2000000 package_daemon
 *   (touch src/servers/package/Volume.cpp first), started by hand after
 *   stopping the system one:
 *	launch_roster stop x-vnd.haiku-package_daemon
 *	./package_daemon &
 *
 * not-listed: the package is in the packages directory before the mount,
 *   but the activation file (left from an earlier session) does not list it,
 *   so packagefs does not activate it. No node monitoring event will tell
 *   package_daemon about it either. This case is deterministic.
 *
 * stale-file: the activation file (left by a killed haikuporter run) names a
 *   package file that is gone and does not name another one that is there,
 *   so packagefs ignores it and activates all packages. package_daemon has to
 *   follow, or its state does not match what is active, and it then only
 *   writes a package moved in later into the activation file, for the next
 *   mount, without activating it. Checks the package that was not listed and
 *   one moved in right after the mount. Deterministic.
 *
 * Usage: unwatched_package_activation_test [rounds [case]]
 * Must be run as root (it mounts file systems).
 */


#include <errno.h>
#include <fs_volume.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <OS.h>


static const char* kPackageName = "pkgd_unwatched_test";
static const char* kPackageFileName = "pkgd_unwatched_test-1-1-any.hpkg";
static const char* kBasePackageName = "pkgd_unwatched_base";
static const char* kBasePackageFileName = "pkgd_unwatched_base-1-1-any.hpkg";
static const char* kExtraPackageName = "pkgd_unwatched_extra";
static const char* kExtraPackageFileName
	= "pkgd_unwatched_extra-1-1-any.hpkg";
static const char* kGonePackageFileName = "pkgd_unwatched_gone-1-1-any.hpkg";

enum {
	CASE_AFTER_MOUNT,
	CASE_NOT_LISTED,
	CASE_STALE_FILE,
	CASE_COUNT
};
static const bigtime_t kTimeout = 10000000;


static bool
exists(const char* path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}


// Waits until the path exists (or no longer exists). Returns the time it
// took, or -1 on timeout.
static bigtime_t
wait_for(const char* path, bool shouldExist, bigtime_t timeout = kTimeout)
{
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		if (exists(path) == shouldExist)
			return system_time() - start;
		snooze(20000);
	}
	return -1;
}


static bool
run(const char* format, const char* a = "", const char* b = "",
	const char* c = "", const char* d = "")
{
	char command[4096];
	snprintf(command, sizeof(command), format, a, b, c, d);
	return system(command) == 0;
}


static bool
build_package(const char* sourceDir, const char* packagePath,
	const char* name)
{
	char command[4096];
	snprintf(command, sizeof(command),
		"rm -rf '%s' && mkdir -p '%s/data/%s' && "
		"echo marker > '%s/data/%s/marker' && "
		"printf 'name %s\\nversion 1-1\\narchitecture any\\n"
		"summary \"package_daemon unwatched package test\"\\n"
		"description \"Activated by unwatched_package_activation_test.\"\\n"
		"packager \"test <test@localhost>\"\\nvendor \"test\"\\n"
		"copyrights { \"none\" }\\nlicenses { \"MIT\" }\\n"
		"provides { %s = 1-1 }\\n' > '%s/.PackageInfo' && "
		"rm -f '%s' && package create -q -C '%s' '%s'",
		sourceDir, sourceDir, name, sourceDir, name, name, name, sourceDir,
		packagePath, sourceDir, packagePath);
	return system(command) == 0;
}


// Runs one round of the given case in a fresh directory. Returns the time
// until the package was active, or -1 if it was not.
static bigtime_t
run_round(const char* baseDir, const char* builtPackage,
	const char* basePackage, const char* extraPackage, int testCase)
{
	bool notListed = testCase == CASE_NOT_LISTED;
	char root[B_PATH_NAME_LENGTH];
	char mountPoint[B_PATH_NAME_LENGTH];
	char packages[B_PATH_NAME_LENGTH];
	char package[B_PATH_NAME_LENGTH];
	char marker[B_PATH_NAME_LENGTH];
	snprintf(root, sizeof(root), "%s/root", baseDir);
	snprintf(mountPoint, sizeof(mountPoint), "%s/boot/system", root);
	snprintf(packages, sizeof(packages), "%s/packages", mountPoint);
	snprintf(package, sizeof(package), "%s/%s", packages, kPackageFileName);
	snprintf(marker, sizeof(marker), "%s/data/%s/marker", mountPoint,
		kPackageName);
	char extraMarker[B_PATH_NAME_LENGTH];
	snprintf(extraMarker, sizeof(extraMarker), "%s/data/%s/marker",
		mountPoint, kExtraPackageName);

	if (!run("rm -rf '%s' && mkdir -p '%s/administrative'", root, packages)) {
		fprintf(stderr, "FAIL: could not create %s\n", packages);
		return -1;
	}

	if (notListed) {
		// An activation file from an earlier session, with another package
		// only. (If it named a package file that is not there, packagefs
		// would ignore it and activate all.)
		char activationFile[B_PATH_NAME_LENGTH];
		snprintf(activationFile, sizeof(activationFile),
			"%s/administrative/activated-packages", packages);
		FILE* file = fopen(activationFile, "w");
		if (file == NULL || fprintf(file, "%s\n", kBasePackageFileName) < 0
			|| fclose(file) != 0
			|| !run("cp '%s' '%s/' && cp '%s' '%s'", basePackage, packages,
				builtPackage, package)) {
			fprintf(stderr, "FAIL: could not set up %s\n", packages);
			return -1;
		}
	} else if (testCase == CASE_STALE_FILE) {
		// Names a package that is gone and the base package, not the extra
		// one, which is there as well.
		char activationFile[B_PATH_NAME_LENGTH];
		snprintf(activationFile, sizeof(activationFile),
			"%s/administrative/activated-packages", packages);
		FILE* file = fopen(activationFile, "w");
		if (file == NULL || fprintf(file, "%s\n%s\n", kGonePackageFileName,
				kBasePackageFileName) < 0
			|| fclose(file) != 0
			|| !run("cp '%s' '%s' '%s/'", basePackage, extraPackage,
				packages)) {
			fprintf(stderr, "FAIL: could not set up %s\n", packages);
			return -1;
		}
	}

	dev_t volume = fs_mount_volume(mountPoint, NULL, "packagefs", 0,
		"type system");
	if (volume < 0) {
		fprintf(stderr, "FAIL: could not mount packagefs at %s: %s\n",
			mountPoint, strerror(volume));
		return -1;
	}

	if (!notListed) {
		// as haikuporter's activateBuildPackage(): a rename right away
		char copy[B_PATH_NAME_LENGTH];
		snprintf(copy, sizeof(copy), "%s/%s", root, kPackageFileName);
		if (!run("cp '%s' '%s'", builtPackage, copy)
			|| rename(copy, package) != 0) {
			fprintf(stderr, "FAIL: could not move the package in\n");
			fs_unmount_volume(mountPoint, 0);
			return -1;
		}
	}

	bigtime_t activated = wait_for(marker, true);
	if (testCase == CASE_STALE_FILE && !exists(extraMarker)) {
		fprintf(stderr, "FAIL: the package the activation file did not "
			"list is not active\n");
		activated = -1;
	}

	// clean up: deactivate, unmount (packagefs must be unmounted before
	// package_daemon can let go of it, so retry for a while)
	unlink(package);
	wait_for(marker, false, 5000000);
	status_t error = B_ERROR;
	for (int i = 0; i < 50; i++) {
		error = fs_unmount_volume(mountPoint, 0);
		if (error == B_OK)
			break;
		snooze(100000);
	}
	if (error != B_OK) {
		fprintf(stderr, "warning: could not unmount %s: %s, forcing\n",
			mountPoint, strerror(error));
		fs_unmount_volume(mountPoint, B_FORCE_UNMOUNT);
	}
	run("rm -rf '%s'", root);
	return activated;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 3;
	if (rounds < 1)
		rounds = 1;

	if (geteuid() != 0) {
		fprintf(stderr, "FAIL: must be run as root\n");
		return 1;
	}

	char baseDir[B_PATH_NAME_LENGTH];
	char sourceDir[B_PATH_NAME_LENGTH];
	char builtPackage[B_PATH_NAME_LENGTH];
	char basePackage[B_PATH_NAME_LENGTH];
	char extraPackage[B_PATH_NAME_LENGTH];
	snprintf(baseDir, sizeof(baseDir), "/boot/home/%s.%d", kPackageName,
		(int)getpid());
	snprintf(sourceDir, sizeof(sourceDir), "%s/source", baseDir);
	snprintf(builtPackage, sizeof(builtPackage), "%s/%s", baseDir,
		kPackageFileName);
	snprintf(basePackage, sizeof(basePackage), "%s/%s", baseDir,
		kBasePackageFileName);
	snprintf(extraPackage, sizeof(extraPackage), "%s/%s", baseDir,
		kExtraPackageFileName);

	if (!run("mkdir -p '%s'", baseDir)
		|| !build_package(sourceDir, builtPackage, kPackageName)
		|| !build_package(sourceDir, basePackage, kBasePackageName)
		|| !build_package(sourceDir, extraPackage, kExtraPackageName)) {
		fprintf(stderr, "FAIL: could not build the test package\n");
		return 1;
	}

	int failures = 0;
	const char* cases[] = { "after-mount", "not-listed", "stale-file" };
	int first = 0;
	int last = CASE_COUNT - 1;
	if (argc > 2) {
		for (int i = 0; i < CASE_COUNT; i++) {
			if (strcmp(argv[2], cases[i]) == 0)
				first = last = i;
		}
	}
	for (int i = first; i <= last; i++) {
		for (int round = 1; round <= rounds; round++) {
			bigtime_t activated = run_round(baseDir, builtPackage,
				basePackage, extraPackage, i);
			if (activated < 0) {
				printf("%s round %d: FAIL: not activated after %d s\n",
					cases[i], round, (int)(kTimeout / 1000000));
				failures++;
			} else {
				printf("%s round %d: activated after %d ms\n", cases[i],
					round, (int)(activated / 1000));
			}
		}
	}

	run("rm -rf '%s'", baseDir);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

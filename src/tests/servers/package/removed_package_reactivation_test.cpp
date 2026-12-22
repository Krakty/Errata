/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Haiku ticket #10104: a package file that is moved out of the packages
 * directory while package_daemon is not running (stopped, or crashed) stays
 * active in packagefs. When package_daemon came back, its state (read from
 * the directory) did not match the active packages, so it only wrote all
 * later changes of that volume into the activation file for the next mount:
 * moving the package back in failed ("package to activate already
 * activated"), or, after the stale activation file fix, was silently not
 * applied, as was any later install or uninstall on the volume.
 *
 * In a fresh packagefs of type system (a new Root, as a haikuporter chroot
 * is) with one active package, this test stops package_daemon, moves the
 * package out, starts package_daemon again and checks that
 *	1. the removed package gets deactivated,
 *	2. moving it back in activates it,
 *	3. a package moved in afterwards is activated,
 *	4. removing the package again deactivates it.
 *
 * Usage: removed_package_reactivation_test [rounds [package_daemon path]]
 * Without a path the system package_daemon is used (launch_roster start);
 * with one, that binary is started by hand instead (and the system one is
 * started again at the end). Must be run as root (it mounts file systems
 * and stops package_daemon).
 */


#include <errno.h>
#include <fs_volume.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <OS.h>


static const char* kPackageName = "pkgd_removed_test";
static const char* kPackageFileName = "pkgd_removed_test-1-1-any.hpkg";
static const char* kNewPackageName = "pkgd_removed_new";
static const char* kNewPackageFileName = "pkgd_removed_new-1-1-any.hpkg";
static const char* kSignature = "x-vnd.haiku-package_daemon";
static const bigtime_t kTimeout = 10000000;


static bool
exists(const char* path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}


static bool
wait_for(const char* path, bool shouldExist, bigtime_t timeout = kTimeout)
{
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		if (exists(path) == shouldExist)
			return true;
		snooze(20000);
	}
	return false;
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
		"summary \"package_daemon removed package test\"\\n"
		"description \"Used by removed_package_reactivation_test.\"\\n"
		"packager \"test <test@localhost>\"\\nvendor \"test\"\\n"
		"copyrights { \"none\" }\\nlicenses { \"MIT\" }\\n"
		"provides { %s = 1-1 }\\n' > '%s/.PackageInfo' && "
		"rm -f '%s' && package create -q -C '%s' '%s'",
		sourceDir, sourceDir, name, sourceDir, name, name, name, sourceDir,
		packagePath, sourceDir, packagePath);
	return system(command) == 0;
}


static team_id
find_daemon()
{
	int32 cookie = 0;
	team_info info;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		// compare the leaf of the executable path (args up to the first space)
		char path[sizeof(info.args)];
		strlcpy(path, info.args, sizeof(path));
		char* space = strchr(path, ' ');
		if (space != NULL)
			*space = '\0';
		const char* name = strrchr(path, '/');
		name = name != NULL ? name + 1 : path;
		if (strcmp(name, "package_daemon") == 0)
			return info.team;
	}
	return -1;
}


static bool
stop_daemon()
{
	run("launch_roster stop %s > /dev/null 2>&1", kSignature);
	for (int i = 0; i < 100; i++) {
		team_id team = find_daemon();
		if (team < 0)
			return true;
		if (i == 50)
			kill_team(team);
		snooze(100000);
	}
	return false;
}


static bool
start_daemon(const char* daemonPath)
{
	if (daemonPath == NULL)
		run("launch_roster start %s > /dev/null 2>&1", kSignature);
	else
		run("'%s' > /dev/null 2>&1 &", daemonPath);
	for (int i = 0; i < 100; i++) {
		if (find_daemon() >= 0) {
			// give it the time to register the volumes
			snooze(3000000);
			return true;
		}
		snooze(100000);
	}
	return false;
}


static bool
check(bool ok, int round, const char* what)
{
	printf("round %d: %s: %s\n", round, what, ok ? "ok" : "FAIL");
	return ok;
}


// Returns the number of failed checks.
static int
run_round(const char* baseDir, const char* builtPackage,
	const char* newPackage, const char* daemonPath, int round)
{
	char root[B_PATH_NAME_LENGTH];
	char mountPoint[B_PATH_NAME_LENGTH];
	char packages[B_PATH_NAME_LENGTH];
	char package[B_PATH_NAME_LENGTH];
	char movedOut[B_PATH_NAME_LENGTH];
	char marker[B_PATH_NAME_LENGTH];
	char newMarker[B_PATH_NAME_LENGTH];
	snprintf(root, sizeof(root), "%s/root", baseDir);
	snprintf(mountPoint, sizeof(mountPoint), "%s/boot/system", root);
	snprintf(packages, sizeof(packages), "%s/packages", mountPoint);
	snprintf(package, sizeof(package), "%s/%s", packages, kPackageFileName);
	snprintf(movedOut, sizeof(movedOut), "%s/%s", root, kPackageFileName);
	snprintf(marker, sizeof(marker), "%s/data/%s/marker", mountPoint,
		kPackageName);
	snprintf(newMarker, sizeof(newMarker), "%s/data/%s/marker", mountPoint,
		kNewPackageName);

	if (!run("rm -rf '%s' && mkdir -p '%s/administrative' && cp '%s' '%s/'",
			root, packages, builtPackage, packages)) {
		fprintf(stderr, "FAIL: could not set up %s\n", packages);
		return 1;
	}

	dev_t volume = fs_mount_volume(mountPoint, NULL, "packagefs", 0,
		"type system");
	if (volume < 0) {
		fprintf(stderr, "FAIL: could not mount packagefs at %s: %s\n",
			mountPoint, strerror(volume));
		return 1;
	}

	int failures = 0;
	// let package_daemon register the new volume
	if (!check(wait_for(marker, true), round, "package active after mount"))
		failures++;
	snooze(3000000);

	if (!check(stop_daemon(), round, "package_daemon stopped"))
		failures++;
	if (rename(package, movedOut) != 0) {
		fprintf(stderr, "FAIL: could not move the package out\n");
		failures++;
	}
	if (!check(start_daemon(daemonPath), round, "package_daemon started"))
		failures++;

	if (!check(wait_for(marker, false), round,
			"package removed while stopped is deactivated"))
		failures++;

	if (rename(movedOut, package) != 0) {
		fprintf(stderr, "FAIL: could not move the package back in\n");
		failures++;
	}
	if (!check(wait_for(marker, true), round,
			"package moved back in is active"))
		failures++;

	char copy[B_PATH_NAME_LENGTH];
	char newPackagePath[B_PATH_NAME_LENGTH];
	snprintf(copy, sizeof(copy), "%s/%s", root, kNewPackageFileName);
	snprintf(newPackagePath, sizeof(newPackagePath), "%s/%s", packages,
		kNewPackageFileName);
	if (!run("cp '%s' '%s'", newPackage, copy)
		|| rename(copy, newPackagePath) != 0) {
		fprintf(stderr, "FAIL: could not move the new package in\n");
		failures++;
	}
	if (!check(wait_for(newMarker, true), round,
			"package moved in afterwards is active"))
		failures++;

	unlink(package);
	if (!check(wait_for(marker, false), round,
			"package removed again is deactivated"))
		failures++;

	// clean up (packagefs must be unmounted before package_daemon can let go
	// of it, so retry for a while)
	unlink(newPackagePath);
	wait_for(newMarker, false, 5000000);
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
	return failures;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 2;
	if (rounds < 1)
		rounds = 1;
	const char* daemonPath = argc > 2 ? argv[2] : NULL;

	if (geteuid() != 0) {
		fprintf(stderr, "FAIL: must be run as root\n");
		return 1;
	}

	char baseDir[B_PATH_NAME_LENGTH];
	char sourceDir[B_PATH_NAME_LENGTH];
	char builtPackage[B_PATH_NAME_LENGTH];
	char newPackage[B_PATH_NAME_LENGTH];
	snprintf(baseDir, sizeof(baseDir), "/boot/home/%s.%d", kPackageName,
		(int)getpid());
	snprintf(sourceDir, sizeof(sourceDir), "%s/source", baseDir);
	snprintf(builtPackage, sizeof(builtPackage), "%s/%s", baseDir,
		kPackageFileName);
	snprintf(newPackage, sizeof(newPackage), "%s/%s", baseDir,
		kNewPackageFileName);

	if (!run("mkdir -p '%s'", baseDir)
		|| !build_package(sourceDir, builtPackage, kPackageName)
		|| !build_package(sourceDir, newPackage, kNewPackageName)) {
		fprintf(stderr, "FAIL: could not build the test packages\n");
		return 1;
	}

	// A package_daemon started by hand has to be running from the start,
	// so that it watches the new volume.
	if (daemonPath != NULL && (!stop_daemon() || !start_daemon(daemonPath))) {
		fprintf(stderr, "FAIL: could not start %s\n", daemonPath);
		return 1;
	}

	int failures = 0;
	for (int round = 1; round <= rounds; round++)
		failures += run_round(baseDir, builtPackage, newPackage, daemonPath,
			round);

	run("rm -rf '%s'", baseDir);

	// leave the system package_daemon running
	if (daemonPath != NULL)
		stop_daemon();
	if (find_daemon() < 0)
		start_daemon(NULL);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

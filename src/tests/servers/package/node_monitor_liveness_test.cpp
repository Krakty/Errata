/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Checks that package_daemon handles every change in a packages directory,
 * even when no other change follows it: a package put into
 * ~/config/packages must get activated, and removing it again must
 * deactivate it, each within a few seconds.
 *
 * package_daemon delays the handling of such changes with a one-shot
 * kHandleNodeMonitorEvents message. To check the case in which that message
 * arrives before the handling time, run this test against a package_daemon
 * built with
 *	jam -sPACKAGE_DAEMON_TEST_EARLY_NODE_MONITOR_MESSAGE=300000 package_daemon
 * (touch src/servers/package/Volume.cpp first), started by hand after
 * stopping the system one:
 *	launch_roster stop x-vnd.haiku-package_daemon
 *	./package_daemon &
 *
 * Usage: node_monitor_liveness_test [rounds]
 */


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>


static const char* kPackageName = "pkgd_liveness_test";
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
wait_for(const char* path, bool shouldExist)
{
	bigtime_t start = system_time();
	while (system_time() - start < kTimeout) {
		if (exists(path) == shouldExist)
			return system_time() - start;
		snooze(20000);
	}
	return -1;
}


static bool
build_package(const char* tempDir, const char* packagePath)
{
	char command[4096];
	snprintf(command, sizeof(command),
		"rm -rf '%s' && mkdir -p '%s/data/%s' && "
		"echo marker > '%s/data/%s/marker' && "
		"printf 'name %s\\nversion 1-1\\narchitecture any\\n"
		"summary \"package_daemon liveness test\"\\n"
		"description \"Activated and deactivated by "
			"node_monitor_liveness_test.\"\\n"
		"packager \"test <test@localhost>\"\\nvendor \"test\"\\n"
		"copyrights { \"none\" }\\nlicenses { \"MIT\" }\\n"
		"provides { %s = 1-1 }\\n' > '%s/.PackageInfo' && "
		"rm -f '%s' && package create -q -C '%s' '%s'",
		tempDir, tempDir, kPackageName, tempDir, kPackageName, kPackageName,
		kPackageName, tempDir, packagePath, tempDir, packagePath);
	return system(command) == 0;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 5;
	if (rounds < 1)
		rounds = 1;

	BPath tempPath;
	BPath packagesPath;
	BPath dataPath;
	if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &tempPath) != B_OK
		|| find_directory(B_USER_PACKAGES_DIRECTORY, &packagesPath) != B_OK
		|| find_directory(B_USER_DATA_DIRECTORY, &dataPath) != B_OK) {
		fprintf(stderr, "FAIL: could not find the directories\n");
		return 1;
	}

	char tempDir[B_PATH_NAME_LENGTH];
	char builtPackage[B_PATH_NAME_LENGTH];
	char installedPackage[B_PATH_NAME_LENGTH];
	char marker[B_PATH_NAME_LENGTH];
	snprintf(tempDir, sizeof(tempDir), "%s/%s.%d", tempPath.Path(),
		kPackageName, (int)getpid());
	snprintf(builtPackage, sizeof(builtPackage), "%s.hpkg", tempDir);
	snprintf(installedPackage, sizeof(installedPackage), "%s/%s-1-1-any.hpkg",
		packagesPath.Path(), kPackageName);
	snprintf(marker, sizeof(marker), "%s/%s/marker", dataPath.Path(),
		kPackageName);

	if (exists(installedPackage) || exists(marker)) {
		fprintf(stderr, "FAIL: %s is already installed\n", kPackageName);
		return 1;
	}

	if (!build_package(tempDir, builtPackage)) {
		fprintf(stderr, "FAIL: could not build the test package\n");
		return 1;
	}

	int failures = 0;
	for (int round = 1; round <= rounds; round++) {
		char command[2048];
		snprintf(command, sizeof(command), "cp '%s' '%s'", builtPackage,
			installedPackage);
		if (system(command) != 0) {
			fprintf(stderr, "FAIL: could not copy the package\n");
			failures++;
			break;
		}

		bigtime_t activated = wait_for(marker, true);
		if (activated < 0) {
			printf("round %d: FAIL: not activated after %d s\n", round,
				(int)(kTimeout / 1000000));
			failures++;
			unlink(installedPackage);
			wait_for(marker, false);
			continue;
		}

		if (unlink(installedPackage) != 0) {
			fprintf(stderr, "FAIL: could not remove the package: %s\n",
				strerror(errno));
			failures++;
			break;
		}

		bigtime_t deactivated = wait_for(marker, false);
		if (deactivated < 0) {
			printf("round %d: activated after %" B_PRIdBIGTIME " ms, "
				"FAIL: still active %d s after the package was removed\n",
				round, activated / 1000, (int)(kTimeout / 1000000));
			failures++;
			break;
				// The removal is only handled with the next change in the
				// packages directory, so another round would hide it.
		}

		printf("round %d: activated after %" B_PRIdBIGTIME " ms, deactivated "
			"after %" B_PRIdBIGTIME " ms\n", round, activated / 1000,
			deactivated / 1000);
	}

	char command[2048];
	snprintf(command, sizeof(command), "rm -rf '%s' '%s'", tempDir,
		builtPackage);
	system(command);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

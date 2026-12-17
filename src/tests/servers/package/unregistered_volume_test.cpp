/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Checks that package_daemon survives packagefs volumes it does not
 * register. The daemon deletes a new Volume when its Init() fails (the
 * volume was unmounted again meanwhile), when it is custom mounted, or when
 * its Root has a volume of that type already. Volume::~Volume() called
 * _SetLatestState(), which asked the Volume's Root -- NULL, as the volume
 * was never registered -- whether it is the system root, and crashed. From
 * then on, every request to the daemon (pkgman, HaikuDepot) waited for good,
 * as the crashed daemon waited for the user in the debugger. haikuporter's
 * chroots mount and unmount packagefs volumes like this; so does
 * concurrent_mount_test, which found it.
 *
 * Each round has 4 threads mount a bindfs and a packagefs of type system
 * and unmount whatever is mounted there for 20 s, as concurrent_mount_test
 * does. After each round, the daemon has to answer a request within 60 s
 * (it may still be busy with the mounts), and be the same team as before.
 *
 * Usage: unregistered_volume_test [rounds]  (as root)
 */


#include <errno.h>
#include <fs_volume.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Messenger.h>
#include <OS.h>
#include <package/PackageDefs.h>

#include <DaemonDefs.h>


static const int kThreads = 4;
static const bigtime_t kRoundTime = 20000000;
static char sMountPoint[B_PATH_NAME_LENGTH];
static char sDevPath[B_PATH_NAME_LENGTH];
static bigtime_t sEnd;
static int32 sMounts;
static const char* kBase = "/boot/system/cache/tmp/unregistered_volume_test";


static bool
run(const char* format, const char* a = "", const char* b = "",
	const char* c = "")
{
	char command[4096];
	snprintf(command, sizeof(command), format, a, b, c);
	return system(command) == 0;
}


// Asks package_daemon for the system installation location's info, the
// request pkgman starts with. Returns its team, or -1 if it did not answer.
static team_id
daemon_answers()
{
	BMessenger daemon(B_PACKAGE_DAEMON_APP_SIGNATURE);
	if (!daemon.IsValid())
		return -1;

	BMessage request(
		BPackageKit::BPrivate::B_MESSAGE_GET_INSTALLATION_LOCATION_INFO);
	request.AddInt32("location",
		BPackageKit::B_PACKAGE_INSTALLATION_LOCATION_SYSTEM);
	BMessage reply;
	if (daemon.SendMessage(&request, &reply, 60000000, 60000000) != B_OK
		|| reply.what != BPackageKit::BPrivate
			::B_MESSAGE_GET_INSTALLATION_LOCATION_INFO_REPLY) {
		return -1;
	}
	return daemon.Team();
}


static status_t
mount_unmount_thread(void*)
{
	while (system_time() < sEnd) {
		fs_mount_volume(sDevPath, NULL, "bindfs", 0, "source /dev");
		if (fs_mount_volume(sMountPoint, NULL, "packagefs", 0, "type system")
				>= 0) {
			atomic_add(&sMounts, 1);
		}
		fs_unmount_volume(sMountPoint, 0);
		fs_unmount_volume(sDevPath, 0);
	}
	return B_OK;
}


static bool
is_mount_point(const char* path)
{
	char parent[B_PATH_NAME_LENGTH];
	snprintf(parent, sizeof(parent), "%s/..", path);
	struct stat st, parentSt;
	return stat(path, &st) == 0 && stat(parent, &parentSt) == 0
		&& st.st_dev != parentSt.st_dev;
}


// Unmounts whatever is mounted on the test's mount points, so that removing
// the test directory cannot reach into the bindfs's source, /dev. Returns
// whether it succeeded.
static bool
unmount_all()
{
	for (int i = 0; i < 600; i++) {
		if (!is_mount_point(sMountPoint) && !is_mount_point(sDevPath))
			return true;
		fs_unmount_volume(sMountPoint, 0);
		fs_unmount_volume(sDevPath, 0);
		snooze(100000);
	}
	fprintf(stderr, "FAIL: could not unmount %s and %s\n", sMountPoint,
		sDevPath);
	return false;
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

	team_id daemon = daemon_answers();
	if (daemon < 0) {
		fprintf(stderr, "FAIL: package_daemon does not answer to begin "
			"with\n");
		return 1;
	}

	snprintf(sMountPoint, sizeof(sMountPoint), "%s/boot/system", kBase);
	snprintf(sDevPath, sizeof(sDevPath), "%s/dev", kBase);
	// The packagefs gets one small package, linked like haikuporter does:
	// reading it keeps the daemon busy long enough for the volume to go.
	if (!unmount_all())
		return 1;
	if (!run("rm -rf --one-file-system '%s' && mkdir -p '%s/packages' && "
			"ln -s /boot/system/packages/$(ls /boot/system/packages "
				"| grep '^zlib-' | head -1) '%s/packages/zlib.hpkg'",
			kBase, sMountPoint, sMountPoint)
		|| !run("mkdir -p '%s'", sDevPath)) {
		fprintf(stderr, "FAIL: could not set up %s\n", sMountPoint);
		return 1;
	}

	int failures = 0;
	for (int round = 1; round <= rounds; round++) {
		sMounts = 0;
		sEnd = system_time() + kRoundTime;
		thread_id threads[kThreads];
		for (int i = 0; i < kThreads; i++) {
			threads[i] = spawn_thread(mount_unmount_thread, "mount",
				B_NORMAL_PRIORITY, NULL);
			resume_thread(threads[i]);
		}
		for (int i = 0; i < kThreads; i++) {
			status_t result;
			wait_for_thread(threads[i], &result);
		}

		team_id now = daemon_answers();
		if (now < 0) {
			fprintf(stderr, "FAIL: round %d: package_daemon does not answer "
				"after %" B_PRId32 " packagefs mounts\n", round, sMounts);
			failures++;
			break;
		}
		if (now != daemon) {
			fprintf(stderr, "FAIL: round %d: package_daemon was restarted "
				"(team %" B_PRId32 ", was %" B_PRId32 ")\n", round, now,
				daemon);
			failures++;
			break;
		}
		printf("ok: round %d: %" B_PRId32 " mounts, package_daemon "
			"answers\n", round, sMounts);

		if (!unmount_all()) {
			failures++;
			break;
		}
	}

	if (unmount_all())
		run("rm -rf --one-file-system '%s'", kBase);
	if (failures > 0) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS: %d rounds\n", rounds);
	return 0;
}

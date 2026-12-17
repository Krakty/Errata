/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	Several threads mount and unmount a bindfs and a packagefs on the same
	two mount points at once, as two haikuporter runs setting up the chroot
	of the same port do. A mount that stacks on top of another one, or fails
	because the other one won, must not leave the kernel with a stale mount.

	Usage: concurrent_mount_test [seconds [threads]]
	Needs a writable directory /tmp; it creates /tmp/concurrent_mount_test.
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <OS.h>
#include <fs_volume.h>


static const char* kBase = "/tmp/concurrent_mount_test";
static char sDevPath[B_PATH_NAME_LENGTH];
static char sSystemPath[B_PATH_NAME_LENGTH];
static bigtime_t sEnd;

static int32 sMounts = 0;
static int32 sMountFailures = 0;
static int32 sUnmounts = 0;


static status_t
mount_unmount_thread(void*)
{
	while (system_time() < sEnd) {
		dev_t dev = fs_mount_volume(sDevPath, NULL, "bindfs", 0,
			"source /dev");
		dev_t system = fs_mount_volume(sSystemPath, NULL, "packagefs", 0,
			"type system");
		atomic_add(dev >= 0 ? &sMounts : &sMountFailures, 1);
		atomic_add(system >= 0 ? &sMounts : &sMountFailures, 1);

		// Unmount whatever is on the mount points now, as the cleanup of
		// haikuporter does, whoever mounted it.
		if (fs_unmount_volume(sSystemPath, 0) == B_OK)
			atomic_add(&sUnmounts, 1);
		if (fs_unmount_volume(sDevPath, 0) == B_OK)
			atomic_add(&sUnmounts, 1);
	}
	return B_OK;
}


static void
make_dir(const char* path)
{
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "mkdir %s: %s\n", path, strerror(errno));
		exit(1);
	}
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 30;
	int threadCount = argc > 2 ? atoi(argv[2]) : 4;
	if (threadCount < 2)
		threadCount = 2;
	if (threadCount > 32)
		threadCount = 32;

	char path[B_PATH_NAME_LENGTH];
	make_dir(kBase);
	snprintf(sDevPath, sizeof(sDevPath), "%s/dev", kBase);
	make_dir(sDevPath);
	snprintf(path, sizeof(path), "%s/boot", kBase);
	make_dir(path);
	snprintf(sSystemPath, sizeof(sSystemPath), "%s/boot/system", kBase);
	make_dir(sSystemPath);
	snprintf(path, sizeof(path), "%s/boot/system/packages", kBase);
	make_dir(path);

	// The packagefs gets one small package, linked like haikuporter does.
	snprintf(path, sizeof(path), "%s/boot/system/packages/zlib.hpkg", kBase);
	unlink(path);
	const char* package = "/boot/system/packages";
	char target[B_PATH_NAME_LENGTH] = "";
	FILE* list = popen("ls /boot/system/packages | grep '^zlib-' | head -1",
		"r");
	char name[B_FILE_NAME_LENGTH];
	if (list != NULL && fgets(name, sizeof(name), list) != NULL) {
		name[strcspn(name, "\n")] = '\0';
		snprintf(target, sizeof(target), "%s/%s", package, name);
	}
	if (list != NULL)
		pclose(list);
	if (target[0] == '\0') {
		fprintf(stderr, "no zlib package in %s\n", package);
		return 1;
	}
	if (symlink(target, path) != 0) {
		fprintf(stderr, "symlink %s: %s\n", target, strerror(errno));
		return 1;
	}

	// The deterministic case first: a packagefs mounted on top of another
	// one on the same mount point. It used to fail after publishing its
	// root, when it could not bind the shine-through directory "packages"
	// the first one had bound, and left the VFS with vnodes of a volume that
	// no longer existed. A second system volume of the same root is refused
	// now, before it publishes anything.
	dev_t first = fs_mount_volume(sSystemPath, NULL, "packagefs", 0,
		"type system");
	dev_t second = fs_mount_volume(sSystemPath, NULL, "packagefs", 0,
		"type system");
	printf("stacked packagefs mounts: %s, %s\n",
		first >= 0 ? "mounted" : strerror(first),
		second >= 0 ? "mounted" : strerror(second));
	while (fs_unmount_volume(sSystemPath, 0) == B_OK)
		;
	if (first < 0 || second != B_BUSY) {
		fprintf(stderr, "FAIL: expected the first mount to work and the "
			"second to fail with B_BUSY\n");
		return 1;
	}

	printf("concurrent_mount_test: %d threads for %d s\n", threadCount,
		seconds);
	sEnd = system_time() + (bigtime_t)seconds * 1000000;

	thread_id threads[32];
	for (int i = 0; i < threadCount; i++) {
		threads[i] = spawn_thread(mount_unmount_thread, "mount",
			B_NORMAL_PRIORITY, NULL);
		resume_thread(threads[i]);
	}
	for (int i = 0; i < threadCount; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}

	// leave the mount points empty
	while (fs_unmount_volume(sSystemPath, 0) == B_OK)
		;
	while (fs_unmount_volume(sDevPath, 0) == B_OK)
		;

	printf("PASS: %" B_PRId32 " mounts, %" B_PRId32 " failed mounts, %"
		B_PRId32 " unmounts, no panic\n", sMounts, sMountFailures,
		sUnmounts);
	return 0;
}

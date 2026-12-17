/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Downloads into a volume without enough free space (haiku#12435).

	Usage: download_free_space_test <large URL> <small URL> <directory>

	<directory> must be on a volume with less free space than the file at
	<large URL> is large, and more than the one at <small URL>.
	The large download must fail with B_DEVICE_FULL and an error string
	that says so, without using up the volume first, and leave no file
	behind. The small one must still succeed.
*/


#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <Entry.h>
#include <Job.h>
#include <OS.h>
#include <Path.h>
#include <Volume.h>

#include <package/Context.h>
#include <package/DownloadFileRequest.h>


using namespace BPackageKit;


static int sFailures = 0;


#define CHECK(condition, ...) \
	do { \
		if (condition) { \
			printf("ok   "); \
		} else { \
			printf("FAIL "); \
			sFailures++; \
		} \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} while (false)


class Listener : public BSupportKit::BJobStateListener {
public:
	virtual void JobFailed(BSupportKit::BJob* job)
	{
		fErrorString = job->ErrorString();
	}

	BString fErrorString;
};


struct Watcher {
	BVolume*		volume;
	off_t			minFree;
	volatile bool	quit;
};


static status_t
watch_free_space(void* data)
{
	Watcher* watcher = (Watcher*)data;
	while (!watcher->quit) {
		off_t freeBytes = watcher->volume->FreeBytes();
		if (freeBytes >= 0 && freeBytes < watcher->minFree)
			watcher->minFree = freeBytes;
		snooze(2000);
	}
	return B_OK;
}


static status_t
download(const char* url, const BEntry& entry, BString& errorString,
	Watcher& watcher)
{
	BDecisionProvider provider;
	Listener listener;
	BContext context(provider, listener);

	watcher.quit = false;
	thread_id thread = spawn_thread(watch_free_space, "watch free space",
		B_NORMAL_PRIORITY, &watcher);
	resume_thread(thread);

	status_t status = DownloadFileRequest(context, url, entry, "").Process();

	watcher.quit = true;
	wait_for_thread(thread, NULL);

	errorString = listener.fErrorString;
	return status;
}


int
main(int argc, char** argv)
{
	if (argc != 4) {
		fprintf(stderr, "Usage: %s <large URL> <small URL> <directory>\n",
			argv[0]);
		return 2;
	}

	struct stat st;
	if (stat(argv[3], &st) != 0) {
		fprintf(stderr, "%s: %s\n", argv[3], strerror(errno));
		return 2;
	}
	BVolume volume(st.st_dev);
	off_t freeBefore = volume.FreeBytes();
	printf("free space before: %" B_PRIdOFF " bytes\n", freeBefore);

	BPath path(argv[3], "large.hpkg");
	BEntry entry(path.Path());
	Watcher watcher = { &volume, freeBefore, false };
	BString errorString;
	status_t status = download(argv[1], entry, errorString, watcher);
	printf("large download: %s\n", strerror(status));
	printf("error string: %s", errorString.String());
	if (errorString.IsEmpty() || !errorString.EndsWith("\n"))
		printf("\n");

	CHECK(status == B_DEVICE_FULL, "fails with B_DEVICE_FULL");
	CHECK(errorString.FindFirst("Not enough free disk space") >= 0,
		"error string says that the space is missing");
	CHECK(watcher.minFree > freeBefore / 2,
		"volume not used up: lowest free space %" B_PRIdOFF " bytes",
		watcher.minFree);
	CHECK(!BEntry(path.Path()).Exists(), "no file left behind");

	BPath smallPath(argv[3], "small.hpkg");
	BEntry smallEntry(smallPath.Path());
	watcher.minFree = volume.FreeBytes();
	status = download(argv[2], smallEntry, errorString, watcher);
	struct stat smallStat;
	CHECK(status == B_OK && stat(smallPath.Path(), &smallStat) == 0
			&& smallStat.st_size > 0,
		"small download: %s", strerror(status));
	smallEntry.Remove();

	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

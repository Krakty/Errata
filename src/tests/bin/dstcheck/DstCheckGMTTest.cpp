/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #5572: dstcheck asked whether the clock was an hour off after a
 * daylight saving time switch even when the hardware clock keeps GMT, where
 * the switch can't put the clock off.
 *
 * The test switches the hardware clock to GMT for the run (and back). It makes
 * dstcheck see a switch (by storing the opposite DST state in its status file
 * and running it in a time zone that has DST now), and checks that dstcheck
 * finishes without waiting for an answer and records the new state. The
 * status file is restored afterwards.
 */


#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <FindDirectory.h>
#include <OS.h>
#include <String.h>

#include <syscalls.h>


static const char* kZones[] = { "Australia/Sydney", "America/New_York" };


static bool
read_file(const char* path, BString& contents)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	char buffer[16];
	ssize_t bytes = read(fd, buffer, sizeof(buffer));
	close(fd);
	contents.SetTo(buffer, bytes > 0 ? bytes : 0);
	return true;
}


static void
write_file(const char* path, const char* contents, size_t length)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
	if (fd < 0)
		return;
	write(fd, contents, length);
	close(fd);
}


int
main(int argc, char** argv)
{
	const char* dstcheck = argc > 1 ? argv[1] : "/bin/dstcheck";

	// find a time zone that has daylight saving time right now
	const char* zone = NULL;
	for (size_t i = 0; i < sizeof(kZones) / sizeof(kZones[0]); i++) {
		setenv("TZ", kZones[i], 1);
		tzset();
		time_t now = time(NULL);
		struct tm tm;
		localtime_r(&now, &tm);
		if (tm.tm_isdst > 0) {
			zone = kZones[i];
			break;
		}
	}
	if (zone == NULL) {
		printf("FAIL: setup, no time zone with DST found\n");
		return 2;
	}

	char path[B_PATH_NAME_LENGTH];
	if (find_directory(B_USER_SETTINGS_DIRECTORY, -1, true, path,
			sizeof(path)) != B_OK) {
		printf("FAIL: setup, no settings directory\n");
		return 2;
	}
	strlcat(path, "/time_dststatus", sizeof(path));

	bool rtcWasGMT = false;
	_kern_get_real_time_clock_is_gmt(&rtcWasGMT);
	if (!rtcWasGMT && _kern_set_real_time_clock_is_gmt(true) != B_OK) {
		printf("FAIL: setup, can't switch the hardware clock to GMT\n");
		return 2;
	}

	BString saved;
	bool hadFile = read_file(path, saved);

	// pretend DST was off the last time dstcheck ran
	write_file(path, "0", 1);

	pid_t child = fork();
	if (child == 0) {
		execl(dstcheck, dstcheck, (char*)NULL);
		_exit(127);
	}

	bool finished = false;
	int status = 0;
	for (int i = 0; i < 50 && !finished; i++) {
		snooze(100000);
		finished = waitpid(child, &status, WNOHANG) == child;
	}
	if (!finished) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
	}

	BString recorded;
	read_file(path, recorded);

	if (hadFile)
		write_file(path, saved.String(), saved.Length());
	else
		unlink(path);
	if (!rtcWasGMT)
		_kern_set_real_time_clock_is_gmt(false);

	printf("zone %s: dstcheck %s, recorded DST state \"%s\"\n", zone,
		finished ? "finished" : "was still waiting after 5 s",
		recorded.String());

	if (!finished) {
		printf("FAIL: dstcheck asked about the clock although it keeps GMT\n");
		return 1;
	}
	if (recorded != "1") {
		printf("FAIL: dstcheck did not record the new DST state\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}

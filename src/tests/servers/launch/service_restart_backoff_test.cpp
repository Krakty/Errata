/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks how the launch_daemon starts a service that keeps exiting right
	after launch:
	- automatic restarts back off: the service is launched at most a few
	  times a minute (Haiku tickets #18165, #14905, where Tracker was
	  relaunched about once a second forever on systems without a display);
	- an explicit start by the user (BLaunchRoster::Start()) launches it
	  right away, also when it is in a target that waits for an event that
	  hasn't happened (as the desktop target does without a desktop), while
	  such a job is never started automatically.

	The test uses its own services, which run this binary with --crash. It
	installs their launch file into the user launch settings directory; the
	user launch_daemon only reads launch files when it starts, so install
	them, reboot, then run the test:

		service_restart_backoff_test --install
		(reboot)
		service_restart_backoff_test [seconds]
		service_restart_backoff_test --uninstall
*/


#include <FindDirectory.h>
#include <LaunchRoster.h>
#include <Message.h>
#include <Path.h>
#include <String.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* kCrashingJob = "x-vnd.renkuos-backoff-test-crash";
static const char* kGatedJob = "x-vnd.renkuos-backoff-test-gated";
static const char* kLaunchFileName = "renkuos-backoff-test";


static int32
count_launches(const char* job, bigtime_t since)
{
	BLaunchRoster roster;
	BMessage info;
	if (roster.GetLog(info) != B_OK)
		return -1;

	BString pattern;
	pattern.SetToFormat("Job \"%s\" launched", job);

	int32 count = 0;
	BMessage logs[2];
	logs[0] = info;
	info.FindMessage("user", &logs[1]);
	for (int l = 0; l < 2; l++) {
		BMessage item;
		for (int32 i = 0; logs[l].FindMessage("item", i, &item) == B_OK; i++) {
			uint64 when;
			const char* message;
			if (item.FindUInt64("when", &when) != B_OK
				|| item.FindString("message", &message) != B_OK)
				continue;
			if ((bigtime_t)when >= since
				&& BString(message).StartsWith(pattern))
				count++;
		}
	}
	return count;
}


static BPath
launch_file()
{
	BPath path;
	find_directory(B_USER_SETTINGS_DIRECTORY, &path, true);
	path.Append("launch");
	mkdir(path.Path(), 0755);
	path.Append(kLaunchFileName);
	return path;
}


static int
install()
{
	image_info image;
	int32 cookie = 0;
	BString self;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
		if (image.type == B_APP_IMAGE) {
			self = image.name;
			break;
		}
	}
	if (self.IsEmpty())
		return 1;

	BPath path = launch_file();
	FILE* file = fopen(path.Path(), "w");
	if (file == NULL) {
		printf("cannot write %s: %s\n", path.Path(), strerror(errno));
		return 1;
	}
	fprintf(file,
		"# installed by service_restart_backoff_test\n"
		"service %s {\n"
		"	launch %s --crash\n"
		"}\n"
		"\n"
		"target renkuos-backoff-test-gated {\n"
		"	on renkuos_backoff_test_never\n"
		"	service %s {\n"
		"		launch %s --crash\n"
		"	}\n"
		"}\n", kCrashingJob, self.String(), kGatedJob, self.String());
	fclose(file);
	printf("installed %s; reboot, then run the test\n", path.Path());
	return 0;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1 && strcmp(argv[1], "--crash") == 0) {
		// the test service: exit right after launch, as if it had crashed
		return 1;
	}
	if (argc > 1 && strcmp(argv[1], "--install") == 0)
		return install();
	if (argc > 1 && strcmp(argv[1], "--uninstall") == 0)
		return unlink(launch_file().Path()) == 0 ? 0 : 1;

	int seconds = argc > 1 ? atoi(argv[1]) : 60;

	BMessage info;
	if (BLaunchRoster().GetJobInfo(kCrashingJob, info) != B_OK
		|| BLaunchRoster().GetJobInfo(kGatedJob, info) != B_OK) {
		printf("FAIL: the test services are not known to the launch_daemon; "
			"run %s --install and reboot first\n", argv[0]);
		return 1;
	}

	int failures = 0;

	// automatic restarts of the crashing service back off; the gated job is
	// never started automatically
	bigtime_t start = system_time();
	snooze(seconds * 1000000LL);
	int32 launches = count_launches(kCrashingJob, start);
	int32 gatedLaunches = count_launches(kGatedJob, 0);
	if (launches < 0) {
		printf("FAIL: cannot read the launch log\n");
		return 1;
	}
	bool ok = launches <= 3;
	printf("%s: the crashing service was launched %d times in %d s\n",
		ok ? "ok" : "FAIL", (int)launches, seconds);
	if (!ok)
		failures++;
	ok = gatedLaunches == 0;
	printf("%s: the job of the waiting target was launched %d times "
		"automatically\n", ok ? "ok" : "FAIL", (int)gatedLaunches);
	if (!ok)
		failures++;

	// explicit starts launch both right away
	const char* jobs[] = { kCrashingJob, kGatedJob };
	for (int i = 0; i < 2; i++) {
		start = system_time();
		status_t status = BLaunchRoster().Start(jobs[i]);
		snooze(2000000);
		launches = count_launches(jobs[i], start);
		ok = status == B_OK && launches >= 1;
		printf("%s: explicit start of %s (%s): launched %d times within "
			"2 s\n", ok ? "ok" : "FAIL", jobs[i], strerror(status),
			(int)launches);
		if (!ok)
			failures++;
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

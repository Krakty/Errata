/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for the headless part of Haiku tickets #18165 and
	#14905: without a display, the user launch_daemon kept starting Tracker,
	Deskbar and the vdagent, which can't run without a desktop, and the
	app_server logged "Cannot initialize Desktop object" for every attempt.

	The desktop session jobs must wait until the app_server has a desktop.
	Run on a system without a display (QEMU -vga none): checks that the jobs
	were never launched and that the app_server logged its failure at most
	once since boot. On a system with a display it checks that the jobs did
	launch.

	Usage: headless_desktop_jobs_test
*/


#include <LaunchRoster.h>
#include <Message.h>
#include <String.h>

#include <stdio.h>
#include <string.h>


static const char* kDesktopJobs[] = {
	"x-vnd.be-trak",
	"x-vnd.be-tskb",
	"x-vnd.renkuos-vdagent",
};


/*!	Counts the lines of the syslog since the last boot that contain \a text.
*/
static int
count_syslog_since_boot(const char* text)
{
	FILE* file = fopen("/var/log/syslog", "r");
	if (file == NULL)
		return -1;

	int count = 0;
	char line[4096];
	while (fgets(line, sizeof(line), file) != NULL) {
		if (strstr(line, "Welcome to syslog debug output") != NULL)
			count = 0;
		else if (strstr(line, text) != NULL)
			count++;
	}
	fclose(file);
	return count;
}


/*!	Counts how often the session launch_daemon launched \a job.
*/
static int
count_launches(const char* job)
{
	BMessage filter;
	filter.AddString("job", job);
	filter.AddBool("userOnly", true);
	BMessage log;
	if (BLaunchRoster().GetLog(filter, log) != B_OK)
		return -1;

	BMessage user;
	if (log.FindMessage("user", &user) == B_OK)
		log = user;

	int count = 0;
	BMessage item;
	for (int32 index = 0; log.FindMessage("item", index, &item) == B_OK;
			index++) {
		const char* message = item.GetString("message", "");
		if (strstr(message, "launched") != NULL)
			count++;
	}
	return count;
}


static bool
has_desktop()
{
	// The app_server sends this line to the syslog when it can't set up a
	// screen; it has a desktop otherwise.
	return count_syslog_since_boot("Cannot initialize Desktop object") == 0;
}


int
main()
{
	bool desktop = has_desktop();
	printf("%s\n", desktop ? "There is a desktop" : "There is no desktop");

	int failures = 0;
	for (size_t i = 0; i < sizeof(kDesktopJobs) / sizeof(kDesktopJobs[0]);
			i++) {
		BMessage info;
		status_t status = BLaunchRoster().GetJobInfo(kDesktopJobs[i], info);
		if (status != B_OK) {
			printf("skip: no job %s (%s)\n", kDesktopJobs[i],
				strerror(status));
			continue;
		}

		int launches = count_launches(kDesktopJobs[i]);
		bool launched = launches > 0 || info.GetBool("running", false);
		bool ok = launched == desktop;
		printf("%s: %s was launched %d times\n", ok ? "ok" : "FAIL",
			kDesktopJobs[i], launches);
		if (!ok)
			failures++;
	}

	if (!desktop) {
		int count = count_syslog_since_boot("Cannot initialize Desktop object");
		bool ok = count <= 1;
		printf("%s: the app_server logged its desktop failure %d times\n",
			ok ? "ok" : "FAIL", count);
		if (!ok)
			failures++;
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */

/*!	Checks that the launch_daemon backs off from relaunching a service that
	keeps exiting right after launch, and that an explicit start by the user
	launches it right away again.

	Run it on a system without a display (Haiku tickets #18165, #14905),
	where Tracker can't run: the launch_daemon used to relaunch it about once
	a second forever. Watches the launch log for a minute: with the backoff
	the service is launched at most a few times. Then starts it with
	BLaunchRoster::Start() and checks that it was launched within 2 s.

	Usage: service_restart_backoff_test [job] [seconds]
*/


#include <LaunchRoster.h>
#include <Message.h>
#include <String.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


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


int
main(int argc, char** argv)
{
	const char* job = argc > 1 ? argv[1] : "x-vnd.be-trak";
	int seconds = argc > 2 ? atoi(argv[2]) : 60;

	int failures = 0;

	bigtime_t start = system_time();
	snooze(seconds * 1000000LL);
	int32 launches = count_launches(job, start);
	if (launches < 0) {
		printf("FAIL: cannot read the launch log\n");
		return 1;
	}
	bool ok = launches <= 3;
	printf("%s: %s launched %d times in %d s\n", ok ? "ok" : "FAIL", job,
		(int)launches, seconds);
	if (!ok)
		failures++;

	start = system_time();
	status_t status = BLaunchRoster().Start(job);
	snooze(2000000);
	launches = count_launches(job, start);
	ok = status == B_OK && launches >= 1;
	printf("%s: explicit start (%s): launched %d times within 2 s\n",
		ok ? "ok" : "FAIL", strerror(status), (int)launches);
	if (!ok)
		failures++;

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

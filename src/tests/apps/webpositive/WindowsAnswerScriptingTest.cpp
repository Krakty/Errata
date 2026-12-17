/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that every window of WebPositive answers scripting.

	WebPositive creates its Console and Cookie windows hidden at start-up
	and never ran their loopers until they were first shown: a message to
	them stayed in their queue. "hey WebPositive get Title of Window <n>"
	waited forever for those windows, and so did any other message sent to
	them, including the console messages the application forwards to the
	Console window, which piled up unread (found by lane D: scripting the
	browser window by index hit one of them).

	Usage: WindowsAnswerScriptingTest [<WebPositive binary>]

	Starts WebPositive, waits for it to settle, and asks each of its windows
	for its title with a 2 s timeout.
*/


#include <Application.h>
#include <Messenger.h>
#include <OS.h>
#include <String.h>

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* kDefaultBinary = "/boot/system/apps/WebPositive";
static const bigtime_t kTimeout = 2000000;


int
main(int argc, char** argv)
{
	const char* binary = argc > 1 ? argv[1] : kDefaultBinary;
	BApplication application(
		"application/x-vnd.RenkuOS-WindowsAnswerScriptingTest");

	pid_t child = fork();
	if (child == 0) {
		int devNull = open("/dev/null", O_WRONLY);
		dup2(devNull, STDOUT_FILENO);
		dup2(devNull, STDERR_FILENO);
		execl(binary, binary, "about:blank", (char*)NULL);
		_exit(127);
	}

	snooze(8000000);
	BMessenger app(NULL, (team_id)child);

	int failures = 0;
	int32 count = -1;
	BMessage request(B_COUNT_PROPERTIES);
	request.AddSpecifier("Window");
	BMessage reply;
	if (app.SendMessage(&request, &reply, kTimeout, kTimeout) != B_OK
		|| reply.FindInt32("result", &count) != B_OK) {
		printf("FAIL: WebPositive does not answer \"count Window\"\n");
		failures++;
	} else
		printf("WebPositive has %" B_PRId32 " windows\n", count);

	bool browserWindowFound = false;
	for (int32 i = 0; i < count; i++) {
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Title");
		request.AddSpecifier("Window", i);
		BMessage reply;
		BString title;
		bigtime_t start = system_time();
		status_t status = app.SendMessage(&request, &reply, kTimeout,
			kTimeout);
		if (status == B_OK && reply.FindString("result", &title) == B_OK) {
			printf("PASS: window %" B_PRId32 " answers: \"%s\"\n", i,
				title.String());
			if (title.EndsWith("WebPositive"))
				browserWindowFound = true;
		} else {
			printf("FAIL: window %" B_PRId32 " does not answer \"get Title\" "
				"(%s after %" B_PRIdBIGTIME " ms)\n", i, strerror(status),
				(system_time() - start) / 1000);
			failures++;
		}
	}
	if (!browserWindowFound) {
		printf("FAIL: no browser window answered\n");
		failures++;
	}

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);

	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that WebPositive's session keeps the URL of a page that failed to
	load (ticket #17624: with the network down, all tabs came back as "New
	tab" after a restart).

	Usage: SessionKeepsFailedURLTest [<WebPositive binary>]

	Removes the session file, starts WebPositive on a URL that cannot load
	(nothing listens on 127.0.0.1 port 9) and on one that can (a data: URL),
	quits it, and looks for both URLs in the "tab" fields of the saved
	session.
*/


#include <Application.h>
#include <File.h>
#include <FindDirectory.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <Path.h>
#include <String.h>

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* kDefaultBinary = "/boot/system/apps/WebPositive";
static const char* kFailingURL = "http://127.0.0.1:9/renkuos-unreachable.html";
static const char* kWorkingURL = "data:text/html,<title>ok</title>working";


int
main(int argc, char** argv)
{
	const char* binary = argc > 1 ? argv[1] : kDefaultBinary;
	BApplication application(
		"application/x-vnd.RenkuOS-SessionKeepsFailedURLTest");

	BPath sessionPath;
	find_directory(B_USER_SETTINGS_DIRECTORY, &sessionPath);
	sessionPath.Append("WebPositive/Session");
	unlink(sessionPath.Path());

	pid_t child = fork();
	if (child == 0) {
		int devNull = open("/dev/null", O_WRONLY);
		dup2(devNull, STDOUT_FILENO);
		dup2(devNull, STDERR_FILENO);
		execl(binary, binary, kFailingURL, kWorkingURL, (char*)NULL);
		_exit(127);
	}

	// Give both loads time to fail or finish.
	snooze(10000000);

	BMessenger app(NULL, (team_id)child);
	app.SendMessage(B_QUIT_REQUESTED);

	int status = 0;
	pid_t result = 0;
	bigtime_t deadline = system_time() + 30000000;
	while ((result = waitpid(child, &status, WNOHANG)) == 0
		&& system_time() < deadline) {
		snooze(100000);
	}
	if (result == 0) {
		printf("FAIL: WebPositive did not quit\n");
		kill(child, SIGKILL);
		return 1;
	}

	BFile file(sessionPath.Path(), B_READ_ONLY);
	BMessage session;
	if (file.InitCheck() != B_OK || session.Unflatten(&file) != B_OK) {
		printf("FAIL: no session saved in %s\n", sessionPath.Path());
		return 1;
	}

	bool foundFailing = false;
	bool foundWorking = false;
	BMessage window;
	for (int32 i = 0; session.FindMessage("window", i, &window) == B_OK; i++) {
		BString url;
		for (int32 j = 0; window.FindString("tab", j, &url) == B_OK; j++) {
			printf("window %" B_PRId32 " tab %" B_PRId32 ": \"%s\"\n", i, j,
				url.String());
			if (url == kFailingURL)
				foundFailing = true;
			else if (url == kWorkingURL)
				foundWorking = true;
		}
	}

	int failures = 0;
	if (!foundFailing) {
		printf("FAIL: the session lost the URL that failed to load\n");
		failures++;
	}
	if (!foundWorking) {
		printf("FAIL: the session lost the URL that loaded\n");
		failures++;
	}
	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

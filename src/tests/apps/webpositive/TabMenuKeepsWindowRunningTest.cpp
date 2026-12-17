/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that WebPositive's window keeps processing messages while the tab
	list menu is open (ticket #15253: an open tab menu froze the page, a
	playing video stopped until the menu was closed).

	Usage: TabMenuKeepsWindowRunningTest [<WebPositive binary>]

	Starts WebPositive, finds its browser window by scripting, and sends the
	"open tab menu" message ('otmn') to every view of that window: only the
	tab bar handles it and opens the menu. The window must then still answer
	a scripting request within 3 seconds.
*/


#include <Application.h>
#include <Message.h>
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
static const bigtime_t kReplyTimeout = 3000000;
static const uint32 kOpenTabMenu = 'otmn';

static BMessenger sApp;
static int32 sWindowIndex = -1;


// Sends a scripting message to the browser window: the application resolves
// the outermost "Window" specifier.
static status_t
SendToWindow(BMessage& message, BMessage* reply)
{
	message.AddSpecifier("Window", sWindowIndex);
	if (reply == NULL)
		return sApp.SendMessage(&message);
	return sApp.SendMessage(&message, reply, kReplyTimeout, kReplyTimeout);
}


static void
AddViewSpecifiers(BMessage& message, const int32* path, int32 depth)
{
	// Specifiers are given innermost first: View path[depth-1] of ... of
	// View path[0] of the window.
	for (int32 i = depth - 1; i >= 0; i--)
		message.AddSpecifier("View", path[i]);
}


static bool
ViewExists(const int32* path, int32 depth)
{
	BMessage request(B_GET_PROPERTY);
	request.AddSpecifier("Frame");
	AddViewSpecifiers(request, path, depth);
	BMessage reply;
	return SendToWindow(request, &reply) == B_OK
		&& reply.what != B_MESSAGE_NOT_UNDERSTOOD
		&& reply.HasRect("result");
}


static int32
SendToAllViews(int32* path, int32 depth)
{
	int32 sent = 0;
	for (int32 index = 0; depth < 16; index++) {
		path[depth] = index;
		if (!ViewExists(path, depth + 1))
			break;
		// Asynchronously: the view that opens the menu does not reply.
		BMessage open(kOpenTabMenu);
		AddViewSpecifiers(open, path, depth + 1);
		if (SendToWindow(open, NULL) == B_OK)
			sent++;
		sent += SendToAllViews(path, depth + 1);
	}
	return sent;
}


static bool
FindBrowserWindow()
{
	// Some windows (a hidden file panel, for one) do not answer: look at
	// the first few windows and skip those.
	for (int32 i = 0; i < 8; i++) {
		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Title");
		request.AddSpecifier("Window", i);
		BMessage reply;
		BString title;
		if (sApp.SendMessage(&request, &reply, 1000000, 1000000) != B_OK
			|| reply.FindString("result", &title) != B_OK) {
			continue;
		}
		if (title.FindFirst("WebPositive") >= 0) {
			sWindowIndex = i;
			return true;
		}
	}
	return false;
}


int
main(int argc, char** argv)
{
	const char* binary = argc > 1 ? argv[1] : kDefaultBinary;
	BApplication application(
		"application/x-vnd.RenkuOS-TabMenuKeepsWindowRunningTest");

	pid_t child = fork();
	if (child == 0) {
		int devNull = open("/dev/null", O_WRONLY);
		dup2(devNull, STDOUT_FILENO);
		dup2(devNull, STDERR_FILENO);
		execl(binary, binary, "about:blank", (char*)NULL);
		_exit(127);
	}

	snooze(5000000);

	int failures = 0;
	// The browser window may be busy for a while after start up.
	sApp = BMessenger(NULL, (team_id)child);
	bool found = false;
	for (int32 attempt = 0; attempt < 5 && !found; attempt++)
		found = FindBrowserWindow();
	if (found)
		printf("browser window: index %" B_PRId32 "\n", sWindowIndex);
	if (!found) {
		printf("FAIL: no WebPositive browser window found\n");
		failures++;
	} else {
		int32 path[16];
		int32 sent = SendToAllViews(path, 0);
		printf("sent the open tab menu message to %" B_PRId32 " views\n",
			sent);
		snooze(1000000);

		BMessage request(B_GET_PROPERTY);
		request.AddSpecifier("Title");
		BMessage reply;
		bigtime_t start = system_time();
		status_t status = SendToWindow(request, &reply);
		if (status != B_OK) {
			printf("FAIL: the window did not answer while the tab menu is "
				"open (%s after %" B_PRIdBIGTIME " ms)\n", strerror(status),
				(system_time() - start) / 1000);
			failures++;
		} else {
			printf("window answered in %" B_PRIdBIGTIME " ms with the tab "
				"menu open\n", (system_time() - start) / 1000);
		}
	}

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);

	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

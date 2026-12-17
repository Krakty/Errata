/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that "Restart" on a cancelled download restarts it without
	opening a browser window.

	Ticket #14664: after cancelling a download in the Downloads window,
	"Restart" started the download again, but also opened a new browser
	window on the download's URL, which stayed blank.

	Usage: RestartDownloadTest [<WebPositive binary>]

	Starts WebPositive on a large attachment served by this test on
	127.0.0.1, finds the download's view in the Downloads window by
	scripting (the parent of the "Download icon" view), sends it the
	messages of its "Cancel" and then its "Restart" button, and checks that
	the server gets a new request for the file while the number of browser
	windows stays the same. WebPositive's saved list of downloads is set
	aside while the test runs, so that its view is the only one, and files
	the test downloads to the Desktop are removed again.
*/


#include <Application.h>
#include <Directory.h>
#include <Entry.h>
#include <FindDirectory.h>
#include <Messenger.h>
#include <OS.h>
#include <Path.h>
#include <String.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <set>
#include <string>


static const char* kDefaultBinary = "/boot/system/apps/WebPositive";
static const uint32 kRestartDownload = 'rsdn';
static const uint32 kCancelDownload = 'cndn';
static const bigtime_t kReplyTimeout = 1000000;

static int sServerSocket = -1;
static int sPort = 0;
static int32 sRequests = 0;
static volatile bool sStopSending = false;

static BMessenger sApp;
static int sFailures = 0;


static void
Check(bool condition, const char* text)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", text);
	fflush(stdout);
	if (!condition)
		sFailures++;
}


// #pragma mark - HTTP server


static bool
Send(int socket, const char* data, size_t length)
{
	while (length > 0) {
		ssize_t written = send(socket, data, length, 0);
		if (written <= 0)
			return false;
		data += written;
		length -= written;
	}
	return true;
}


static status_t
connection_thread(void* data)
{
	int client = (int)(addr_t)data;

	char buffer[4096];
	size_t length = 0;
	while (length < sizeof(buffer) - 1) {
		ssize_t bytes = recv(client, buffer + length,
			sizeof(buffer) - 1 - length, 0);
		if (bytes <= 0)
			break;
		length += bytes;
		buffer[length] = '\0';
		if (strstr(buffer, "\r\n\r\n") != NULL)
			break;
	}
	buffer[length] = '\0';

	if (strncmp(buffer, "GET /download.bin ", 18) != 0) {
		const char* notFound = "HTTP/1.0 404 Not Found\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\nnot found";
		Send(client, notFound, strlen(notFound));
		close(client);
		return B_OK;
	}

	atomic_add(&sRequests, 1);
	const off_t size = 2000LL * 1024 * 1024;
	BString header;
	header.SetToFormat("HTTP/1.0 200 OK\r\n"
		"Content-Type: application/octet-stream\r\n"
		"Content-Disposition: attachment; filename=\"RestartDownloadTest.bin\""
		"\r\nContent-Length: %" B_PRIdOFF "\r\nConnection: close\r\n\r\n",
		size);
	Send(client, header.String(), header.Length());

	// Send at about 1 MB/s until the client goes away. A client that stops
	// reading without closing the connection is dropped after 2 s.
	struct timeval timeout = { 2, 0 };
	setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	char chunk[64 * 1024];
	memset(chunk, 'x', sizeof(chunk));
	for (off_t sent = 0; sent < size && !sStopSending;
			sent += sizeof(chunk)) {
		if (!Send(client, chunk, sizeof(chunk)))
			break;
		snooze(60000);
	}
	close(client);
	return B_OK;
}


static status_t
accept_thread(void*)
{
	while (true) {
		int client = accept(sServerSocket, NULL, NULL);
		if (client < 0) {
			if (errno == EINTR)
				continue;
			return B_OK;
		}
		resume_thread(spawn_thread(&connection_thread, "http connection",
			B_NORMAL_PRIORITY, (void*)(addr_t)client));
	}
}


static bool
StartServer()
{
	sServerSocket = socket(AF_INET, SOCK_STREAM, 0);
	if (sServerSocket < 0)
		return false;
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_len = sizeof(address);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(sServerSocket, (sockaddr*)&address, sizeof(address)) != 0
		|| listen(sServerSocket, 16) != 0) {
		return false;
	}
	socklen_t length = sizeof(address);
	getsockname(sServerSocket, (sockaddr*)&address, &length);
	sPort = ntohs(address.sin_port);
	return resume_thread(spawn_thread(&accept_thread, "http accept",
		B_NORMAL_PRIORITY, NULL)) == B_OK;
}


// #pragma mark - scripting


static void
AddViewSpecifiers(BMessage& message, const int32* path, int32 depth)
{
	// Innermost first: View path[depth - 1] of ... of View path[0].
	for (int32 i = depth - 1; i >= 0; i--)
		message.AddSpecifier("View", path[i]);
}


static status_t
SendToWindow(int32 window, BMessage& message, BMessage* reply)
{
	message.AddSpecifier("Window", window);
	if (reply == NULL)
		return sApp.SendMessage(&message, (BHandler*)NULL, kReplyTimeout);
	return sApp.SendMessage(&message, reply, kReplyTimeout, kReplyTimeout);
}


static bool
WindowTitle(int32 window, BString& title)
{
	BMessage request(B_GET_PROPERTY);
	request.AddSpecifier("Title");
	BMessage reply;
	return SendToWindow(window, request, &reply) == B_OK
		&& reply.FindString("result", &title) == B_OK;
}


static bool
ViewName(int32 window, const int32* path, int32 depth, BString& name)
{
	BMessage request(B_GET_PROPERTY);
	request.AddSpecifier("InternalName");
	AddViewSpecifiers(request, path, depth);
	BMessage reply;
	if (SendToWindow(window, request, &reply) != B_OK
		|| reply.what == B_MESSAGE_NOT_UNDERSTOOD) {
		return false;
	}
	int32 error;
	if (reply.FindInt32("error", &error) == B_OK && error != B_OK)
		return false;
	if (reply.FindString("result", &name) != B_OK)
		name = "";
	return true;
}


/*!	Finds the first view named "Download icon" below the given path, depth
	first, and stores the path of its parent, the DownloadProgressView, in
	\a found.
*/
static int32
FindDownloadView(int32 window, int32* path, int32 depth, int32* found)
{
	for (int32 index = 0; depth < 16; index++) {
		path[depth] = index;
		BString name;
		if (!ViewName(window, path, depth + 1, name))
			break;
		if (name == "Download icon") {
			memcpy(found, path, depth * sizeof(int32));
			return depth;
		}
		int32 foundDepth = FindDownloadView(window, path, depth + 1, found);
		if (foundDepth > 0)
			return foundDepth;
	}
	return 0;
}


static int32
FindWindow(const char* title)
{
	for (int32 i = 0; i < 12; i++) {
		BString windowTitle;
		if (WindowTitle(i, windowTitle) && windowTitle == title)
			return i;
	}
	return -1;
}


/*!	Counts the browser windows: their titles end in "WebPositive" (the page
	title, if any, comes first). Windows that do not answer, like hidden
	file panels, are not browser windows.
*/
static int32
CountBrowserWindows()
{
	int32 count = 0;
	for (int32 i = 0; i < 16; i++) {
		BString title;
		if (WindowTitle(i, title) && title.EndsWith("WebPositive"))
			count++;
	}
	return count;
}


static bool
SendToDownloadView(int32 window, uint32 what)
{
	int32 path[16];
	int32 found[16];
	int32 depth = FindDownloadView(window, path, 0, found);
	if (depth == 0)
		return false;
	BMessage message(what);
	AddViewSpecifiers(message, found, depth);
	return SendToWindow(window, message, NULL) == B_OK;
}


static void
DesktopEntries(std::set<std::string>& entries)
{
	BPath path;
	if (find_directory(B_DESKTOP_DIRECTORY, &path) != B_OK)
		return;
	BDirectory directory(path.Path());
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		char name[B_FILE_NAME_LENGTH];
		if (entry.GetName(name) == B_OK)
			entries.insert(name);
	}
}


static void
RemoveNewDesktopEntries(const std::set<std::string>& before)
{
	BPath path;
	if (find_directory(B_DESKTOP_DIRECTORY, &path) != B_OK)
		return;
	BDirectory directory(path.Path());
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		char name[B_FILE_NAME_LENGTH];
		if (entry.GetName(name) == B_OK && before.find(name) == before.end()
			&& !entry.IsDirectory()) {
			entry.Remove();
		}
	}
}


/*!	Moves WebPositive's list of downloads aside, so that the Downloads window
	only shows the test's download, or puts it back.
*/
static void
SetDownloadListAside(bool aside)
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("WebPositive") != B_OK) {
		return;
	}
	BPath list(path.Path(), "Downloads");
	BPath saved(path.Path(), "Downloads.RestartDownloadTest");
	if (aside)
		rename(list.Path(), saved.Path());
	else {
		unlink(list.Path());
		rename(saved.Path(), list.Path());
	}
}


static bool
WaitForRequests(int32 count, bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;
	while (atomic_get(&sRequests) < count) {
		if (system_time() > deadline)
			return false;
		snooze(100000);
	}
	return true;
}


int
main(int argc, char** argv)
{
	const char* binary = argc > 1 ? argv[1] : kDefaultBinary;
	BApplication application("application/x-vnd.RenkuOS-RestartDownloadTest");

	if (!StartServer()) {
		Check(false, "the HTTP server starts");
		return 1;
	}
	BString url;
	url.SetToFormat("http://127.0.0.1:%d/download.bin", sPort);

	std::set<std::string> desktopBefore;
	DesktopEntries(desktopBefore);

	SetDownloadListAside(true);

	pid_t child = fork();
	if (child == 0) {
		int devNull = open("/dev/null", O_WRONLY);
		dup2(devNull, STDOUT_FILENO);
		dup2(devNull, STDERR_FILENO);
		execl(binary, binary, url.String(), (char*)NULL);
		_exit(127);
	}
	sApp = BMessenger(NULL, (team_id)child);

	BString text;
	bool started = WaitForRequests(1, 30000000);
	text.SetToFormat("WebPositive requests %s", url.String());
	Check(started, text.String());

	int32 downloads = -1;
	if (started) {
		snooze(3000000);
		sApp = BMessenger(NULL, (team_id)child);
		downloads = FindWindow("Downloads");
		Check(downloads >= 0, "the Downloads window answers scripting");
	}

	if (downloads >= 0) {
		Check(SendToDownloadView(downloads, kCancelDownload),
			"\"Cancel\" is sent to the download's view");
		snooze(3000000);

		int32 windows = CountBrowserWindows();
		int32 requests = atomic_get(&sRequests);
		Check(SendToDownloadView(downloads, kRestartDownload),
			"\"Restart\" is sent to the download's view");

		bool restarted = WaitForRequests(requests + 1, 20000000);
		text.SetToFormat("the download restarts: %" B_PRId32 " requests "
			"before \"Restart\", %" B_PRId32 " after", requests,
			atomic_get(&sRequests));
		Check(restarted, text.String());

		snooze(3000000);
		int32 windowsAfter = CountBrowserWindows();
		text.SetToFormat("#14664: no browser window opens on \"Restart\" "
			"(%" B_PRId32 " before, %" B_PRId32 " after)", windows,
			windowsAfter);
		Check(windows >= 1 && windowsAfter == windows, text.String());

		SendToDownloadView(downloads, kCancelDownload);
	}

	sStopSending = true;
	snooze(1000000);
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	snooze(500000);
	RemoveNewDesktopEntries(desktopBefore);
	SetDownloadListAside(false);

	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

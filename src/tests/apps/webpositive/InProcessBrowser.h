/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef IN_PROCESS_BROWSER_H
#define IN_PROCESS_BROWSER_H

/*!	Helpers for tests that run WebPositive in their own team.

	The test is linked with WebPositive's sources (libwebpositive_in_process.a,
	see the Jamfile), creates the real BrowserApp and runs the test function
	in a thread of its own while the application runs. The test function can
	lock the browser windows and look at their views, tabs and pages, which
	scripting cannot reach. Web views and pages must be created in the
	application thread: open windows and tabs with OpenBrowserWindow() and
	OpenTab(), which ask BrowserApp for them. A small HTTP server on 127.0.0.1 serves pages
	whose timing the test controls.

	Usage:
		static void
		Test()
		{
			BrowserWindow* window = OpenBrowserWindow("about:blank");
			...
			CHECK(condition, "what was expected");
		}

		int
		main()
		{
			return RunInProcessBrowserTest(Test);
		}

	The process ends with _exit() when the test function returns, without
	saving settings or the session: exit status 0 when every CHECK passed.
*/


#include <Application.h>
#include <Autolock.h>
#include <OS.h>
#include <String.h>
#include <View.h>
#include <WebPage.h>
#include <WebView.h>
#include <Window.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <functional>
#include <set>

#include "BrowserApp.h"
#include "BrowserWindow.h"
#include "TabContainerView.h"
#include "TabView.h"


static int32 sCheckCount = 0;
static int32 sFailureCount = 0;


static void
Check(bool condition, const char* format, ...)
{
	atomic_add(&sCheckCount, 1);
	if (!condition)
		atomic_add(&sFailureCount, 1);

	char buffer[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	printf("%s: %s\n", condition ? "PASS" : "FAIL", buffer);
	fflush(stdout);
}


#define CHECK(condition, ...) Check((condition), __VA_ARGS__)


//! Polls \a condition every 50 ms until it is true or \a timeout has passed.
static bool
WaitUntil(const std::function<bool()>& condition, bigtime_t timeout)
{
	bigtime_t deadline = system_time() + timeout;
	while (true) {
		if (condition())
			return true;
		if (system_time() > deadline)
			return false;
		snooze(50000);
	}
}


static int32
CountBrowserWindows(std::set<BrowserWindow*>* windows = NULL)
{
	int32 count = 0;
	for (int32 i = 0; BWindow* window = be_app->WindowAt(i); i++) {
		BrowserWindow* browserWindow = dynamic_cast<BrowserWindow*>(window);
		if (browserWindow == NULL)
			continue;
		count++;
		if (windows != NULL)
			windows->insert(browserWindow);
	}
	return count;
}


//! Finds the first view of type \a T below \a parent (depth first).
template<typename T>
static T*
FindView(BView* parent)
{
	for (int32 i = 0; BView* child = parent->ChildAt(i); i++) {
		T* view = dynamic_cast<T*>(child);
		if (view != NULL)
			return view;
		view = FindView<T>(child);
		if (view != NULL)
			return view;
	}
	return NULL;
}


//! Finds the first view of type \a T for which \a match() is true.
template<typename T>
static T*
FindView(BView* parent, const std::function<bool(T*)>& match)
{
	for (int32 i = 0; BView* child = parent->ChildAt(i); i++) {
		T* view = dynamic_cast<T*>(child);
		if (view != NULL && match(view))
			return view;
		view = FindView<T>(child, match);
		if (view != NULL)
			return view;
	}
	return NULL;
}


template<typename T>
static T*
FindView(BWindow* window)
{
	for (int32 i = 0; BView* child = window->ChildAt(i); i++) {
		T* view = dynamic_cast<T*>(child);
		if (view != NULL)
			return view;
		view = FindView<T>(child);
		if (view != NULL)
			return view;
	}
	return NULL;
}


template<typename T>
static T*
FindView(BWindow* window, const std::function<bool(T*)>& match)
{
	for (int32 i = 0; BView* child = window->ChildAt(i); i++) {
		T* view = dynamic_cast<T*>(child);
		if (view != NULL && match(view))
			return view;
		view = FindView<T>(child, match);
		if (view != NULL)
			return view;
	}
	return NULL;
}


/*!	Asks the application for a new browser window on \a url, as the "New
	window" menu item does, and returns it once it is shown.
*/
static BrowserWindow*
OpenBrowserWindow(const char* url)
{
	std::set<BrowserWindow*> before;
	CountBrowserWindows(&before);

	BMessage message(NEW_WINDOW);
	message.AddString("url", url);
	be_app->PostMessage(&message);

	BrowserWindow* window = NULL;
	WaitUntil([&]() {
		std::set<BrowserWindow*> now;
		CountBrowserWindows(&now);
		for (std::set<BrowserWindow*>::iterator it = now.begin();
				it != now.end(); it++) {
			if (before.find(*it) == before.end()) {
				window = *it;
				return true;
			}
		}
		return false;
	}, 20000000);

	if (window == NULL) {
		CHECK(false, "a new browser window opens for %s", url);
		return NULL;
	}
	WaitUntil([&]() {
		BAutolock _(window);
		return !window->IsHidden();
	}, 10000000);
	return window;
}


static int32
CountTabs(BrowserWindow* window)
{
	BAutolock _(window);
	TabContainerView* tabs = FindView<TabContainerView>(window);
	return tabs != NULL ? tabs->LastTabIndex() : -1;
		// the last layout item is the filler, not a tab
}


static BString
TabLabel(BrowserWindow* window, int32 index)
{
	BAutolock _(window);
	TabContainerView* tabs = FindView<TabContainerView>(window);
	if (tabs == NULL)
		return "<no tab container>";
	TabView* tab = tabs->TabAt(index);
	if (tab == NULL)
		return "<no tab>";
	return tab->Label();
}


/*!	Asks the application for a new tab on \a url in \a window, as the
	"New tab" menu item does, and waits until it is there.
*/
static bool
OpenTab(BrowserWindow* window, const char* url, bool select = true)
{
	int32 before = CountTabs(window);

	BMessage message(NEW_TAB);
	message.AddPointer("window", window);
	message.AddString("url", url);
	message.AddBool("select", select);
	be_app->PostMessage(&message);

	bool opened = WaitUntil([&]() { return CountTabs(window) > before; },
		10000000);
	if (!opened)
		CHECK(false, "a new tab opens for %s", url);
	return opened;
}


// #pragma mark - HTTP server


/*!	A minimal HTTP/1.0 server on 127.0.0.1. Each connection is handled in a
	thread of its own by the handler given to Start(), which gets the request
	path and the socket and writes the whole response.
*/
class TestHttpServer {
public:
	typedef std::function<void(const BString& path, int socket)> Handler;

	TestHttpServer()
		:
		fSocket(-1),
		fPort(0),
		fRequests(0)
	{
	}

	bool Start(const Handler& handler)
	{
		fHandler = handler;
		fSocket = socket(AF_INET, SOCK_STREAM, 0);
		if (fSocket < 0)
			return false;
		int one = 1;
		setsockopt(fSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

		sockaddr_in address;
		memset(&address, 0, sizeof(address));
		address.sin_family = AF_INET;
		address.sin_len = sizeof(address);
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = 0;
		if (bind(fSocket, (sockaddr*)&address, sizeof(address)) != 0
			|| listen(fSocket, 16) != 0) {
			return false;
		}
		socklen_t length = sizeof(address);
		getsockname(fSocket, (sockaddr*)&address, &length);
		fPort = ntohs(address.sin_port);

		thread_id thread = spawn_thread(&_AcceptThread, "http accept",
			B_NORMAL_PRIORITY, this);
		return resume_thread(thread) == B_OK;
	}

	BString URL(const char* path) const
	{
		BString url;
		url.SetToFormat("http://127.0.0.1:%d%s", fPort, path);
		return url;
	}

	int32 CountRequests() const
	{
		return atomic_get((int32*)&fRequests);
	}

	static bool Send(int socket, const char* data, size_t length = 0)
	{
		if (length == 0)
			length = strlen(data);
		while (length > 0) {
			ssize_t written = send(socket, data, length, 0);
			if (written <= 0)
				return false;
			data += written;
			length -= written;
		}
		return true;
	}

	static bool SendHeader(int socket, const char* contentType,
		off_t contentLength = -1, const char* extraHeaders = "")
	{
		BString header;
		header.SetToFormat("HTTP/1.0 200 OK\r\nContent-Type: %s\r\n"
			"Connection: close\r\nCache-Control: no-store\r\n%s",
			contentType, extraHeaders);
		if (contentLength >= 0)
			header << "Content-Length: " << contentLength << "\r\n";
		header << "\r\n";
		return Send(socket, header.String());
	}

private:
	struct Connection {
		TestHttpServer*	server;
		int				socket;
	};

	static status_t _AcceptThread(void* data)
	{
		TestHttpServer* server = (TestHttpServer*)data;
		while (true) {
			int client = accept(server->fSocket, NULL, NULL);
			if (client < 0) {
				if (errno == EINTR)
					continue;
				return B_OK;
			}
			Connection* connection = new Connection;
			connection->server = server;
			connection->socket = client;
			thread_id thread = spawn_thread(&_ConnectionThread,
				"http connection", B_NORMAL_PRIORITY, connection);
			resume_thread(thread);
		}
	}

	static status_t _ConnectionThread(void* data)
	{
		Connection* connection = (Connection*)data;
		int client = connection->socket;
		TestHttpServer* server = connection->server;
		delete connection;

		// Read the request header up to the empty line.
		BString request;
		char buffer[1024];
		while (request.FindFirst("\r\n\r\n") < 0) {
			ssize_t bytes = recv(client, buffer, sizeof(buffer), 0);
			if (bytes <= 0)
				break;
			request.Append(buffer, bytes);
		}

		BString path;
		int32 start = request.FindFirst(' ');
		int32 end = start >= 0 ? request.FindFirst(' ', start + 1) : -1;
		if (end > start)
			request.CopyInto(path, start + 1, end - start - 1);

		atomic_add(&server->fRequests, 1);
		server->fHandler(path, client);
		close(client);
		return B_OK;
	}

private:
	int					fSocket;
	int					fPort;
	int32				fRequests;
	Handler				fHandler;
};


// #pragma mark - running the test


typedef void (*InProcessTestFunction)();

static InProcessTestFunction sTestFunction;
static bigtime_t sTestTimeout;


static status_t
TestWatchdogThread(void*)
{
	snooze(sTestTimeout);
	printf("FAIL: the test did not finish within %" B_PRIdBIGTIME " s\n",
		sTestTimeout / 1000000);
	fflush(stdout);
	_exit(2);
	return B_OK;
}


static status_t
TestThread(void*)
{
	// Wait until BrowserApp has opened its first window, so the application
	// is fully initialized (settings, download listener, web context).
	if (!WaitUntil([]() { return CountBrowserWindows() > 0; }, 30000000)) {
		CHECK(false, "WebPositive opens its first window");
	} else
		sTestFunction();

	printf("%" B_PRId32 " checks, %" B_PRId32 " failed\n", sCheckCount,
		sFailureCount);
	fflush(stdout);
	_exit(sFailureCount == 0 ? 0 : 1);
	return B_OK;
}


static int
RunInProcessBrowserTest(InProcessTestFunction test,
	bigtime_t timeout = 120000000)
{
	sTestFunction = test;
	sTestTimeout = timeout;

	new BrowserApp();

	resume_thread(spawn_thread(&TestWatchdogThread, "test watchdog",
		B_NORMAL_PRIORITY, NULL));
	resume_thread(spawn_thread(&TestThread, "test", B_NORMAL_PRIORITY, NULL));

	be_app->Run();

	// Not reached normally: the test thread ends the team.
	printf("FAIL: WebPositive quit before the test finished\n");
	return 1;
}


#endif	// IN_PROCESS_BROWSER_H

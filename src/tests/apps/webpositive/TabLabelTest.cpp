/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks the tab label of pages without a title.

	Ticket #13692: a local plain text file (or any page without <title>) gave
	an empty tab label, while the window title fell back to the file name.
	Ticket #15972: while a page loads, before its <title> has arrived, the
	tab label was empty as well.

	Runs WebPositive in this team (see InProcessBrowser.h) and reads the tab
	labels from the window's TabContainerView.
*/


#include <Directory.h>
#include <File.h>
#include <FindDirectory.h>
#include <Path.h>

#include "InProcessBrowser.h"


static TestHttpServer sServer;
static sem_id sSlowPageRelease;


static void
HandleRequest(const BString& path, int socket)
{
	if (path == "/untitled.html") {
		const char* body = "<html><body><p>No title here.</p></body></html>";
		TestHttpServer::SendHeader(socket, "text/html", strlen(body));
		TestHttpServer::Send(socket, body);
	} else if (path == "/titled.html") {
		const char* body = "<html><head><title>Titled page</title></head>"
			"<body><p>A title.</p></body></html>";
		TestHttpServer::SendHeader(socket, "text/html", strlen(body));
		TestHttpServer::Send(socket, body);
	} else if (path == "/slow.html") {
		// The header and the start of the document arrive at once, so the
		// page is committed; its title only comes when the test releases it.
		TestHttpServer::SendHeader(socket, "text/html");
		TestHttpServer::Send(socket, "<html><head>");
		char padding[2048];
		memset(padding, ' ', sizeof(padding));
		TestHttpServer::Send(socket, padding, sizeof(padding));
		acquire_sem_etc(sSlowPageRelease, 1, B_RELATIVE_TIMEOUT, 30000000);
		TestHttpServer::Send(socket, "<title>Slow page</title></head>"
			"<body><p>Done.</p></body></html>");
	} else {
		const char* body = "not found";
		TestHttpServer::Send(socket, "HTTP/1.0 404 Not Found\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\n");
		TestHttpServer::Send(socket, body);
	}
}


static BString
WindowTitle(BrowserWindow* window)
{
	BAutolock _(window);
	return window->Title();
}


static void
LoadInCurrentTab(BrowserWindow* window, const BString& url)
{
	BAutolock _(window);
	window->CurrentWebView()->LoadURL(url.String());
}


static bool
WaitForLabel(BrowserWindow* window, const char* label, bigtime_t timeout)
{
	return WaitUntil([&]() { return TabLabel(window, 0) == label; }, timeout);
}


static void
Test()
{
	sSlowPageRelease = create_sem(0, "slow page");
	if (!sServer.Start(&HandleRequest)) {
		CHECK(false, "the HTTP server starts");
		return;
	}

	// A local plain text file.
	BPath path;
	find_directory(B_SYSTEM_TEMP_DIRECTORY, &path);
	path.Append("TabLabelTest");
	create_directory(path.Path(), 0755);
	path.Append("plain.txt");
	BFile file(path.Path(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	file.Write("Just some text.\n", 16);
	file.Unset();

	BString fileURL("file://");
	fileURL << path.Path();

	BrowserWindow* window = OpenBrowserWindow(fileURL.String());
	if (window == NULL)
		return;

	WaitUntil([&]() { return WindowTitle(window) != ""
		&& WindowTitle(window).FindFirst("plain.txt") >= 0; }, 10000000);
	snooze(500000);
	BString label = TabLabel(window, 0);
	CHECK(label == "plain.txt",
		"#13692: tab label of %s is \"plain.txt\" (is \"%s\", window title "
		"\"%s\")", fileURL.String(), label.String(),
		WindowTitle(window).String());

	// An HTML page without <title>.
	BString url = sServer.URL("/untitled.html");
	LoadInCurrentTab(window, url);
	WaitUntil([&]() { return WindowTitle(window).FindFirst("untitled.html")
		>= 0; }, 10000000);
	snooze(500000);
	label = TabLabel(window, 0);
	CHECK(label == "untitled.html",
		"#13692: tab label of %s is \"untitled.html\" (is \"%s\")",
		url.String(), label.String());

	// A page with a title keeps showing it.
	url = sServer.URL("/titled.html");
	LoadInCurrentTab(window, url);
	bool titled = WaitForLabel(window, "Titled page", 10000000);
	CHECK(titled, "tab label of %s is \"Titled page\" (is \"%s\")",
		url.String(), TabLabel(window, 0).String());

	// While a page loads, before its title is there (#15972).
	url = sServer.URL("/slow.html");
	LoadInCurrentTab(window, url);
	// Wait until the old title is gone: the new page has been committed.
	WaitUntil([&]() { return TabLabel(window, 0) != "Titled page"; },
		10000000);
	snooze(1000000);
	label = TabLabel(window, 0);
	CHECK(label == "slow.html",
		"#15972: tab label while %s loads is \"slow.html\" (is \"%s\")",
		url.String(), label.String());

	release_sem(sSlowPageRelease);
	bool loaded = WaitForLabel(window, "Slow page", 10000000);
	CHECK(loaded, "tab label of %s is \"Slow page\" once loaded (is \"%s\")",
		url.String(), TabLabel(window, 0).String());

	// Reloading it: the label must not go empty either.
	{
		BAutolock _(window);
		window->CurrentWebView()->Reload();
	}
	WaitUntil([&]() { return TabLabel(window, 0) != "Slow page"; }, 5000000);
	snooze(1000000);
	label = TabLabel(window, 0);
	CHECK(label.Length() > 0,
		"#15972: tab label while %s reloads is not empty (is \"%s\")",
		url.String(), label.String());
	release_sem(sSlowPageRelease);
	WaitForLabel(window, "Slow page", 10000000);
}


int
main()
{
	return RunInProcessBrowserTest(&Test);
}

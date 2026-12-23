/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Ticket #19413: opening a URL whose application fails to start showed
	nothing. Opens the URL as an application does and looks for the alert
	of BUrl::OpenWithPreferredApplication(), which has to name the
	application.

	Usage: UrlOpenFailureTest <url> <application name>
	(run by url_open_failure_test.sh, which sets up an application that
	cannot start)
*/


#include <stdio.h>
#include <string.h>

#include <Alert.h>
#include <Application.h>
#include <String.h>
#include <TextView.h>
#include <Url.h>


int
main(int argc, char** argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s <url> <application name>\n", argv[0]);
		return 2;
	}

	BApplication app("application/x-vnd.Errata-UrlOpenFailureTest");

	BUrl url(argv[1], true);
	status_t status = url.OpenWithPreferredApplication();
	printf("OpenWithPreferredApplication(): %s\n", strerror(status));
	if (status == B_OK) {
		printf("FAIL: the application started\n");
		return 1;
	}

	// the alert does not wait for an answer; it is there on return
	BString text;
	for (int32 i = 0; BWindow* window = app.WindowAt(i); i++) {
		BAlert* alert = dynamic_cast<BAlert*>(window);
		if (alert == NULL || !alert->Lock())
			continue;
		text = alert->TextView()->Text();
		alert->Quit();
		break;
	}

	if (text.IsEmpty()) {
		printf("FAIL: no alert\n");
		return 1;
	}
	printf("alert: %s\n", text.String());

	if (text.FindFirst(argv[2]) < 0 || text.FindFirst(argv[1]) < 0
		|| text.FindFirst(strerror(status)) < 0) {
		printf("FAIL: the alert does not name the URL, the application "
			"\"%s\" and the error\n", argv[2]);
		return 1;
	}

	// without asking: no alert
	status = url.OpenWithPreferredApplication(false);
	if (app.CountWindows() != 0) {
		printf("FAIL: alert although told not to ask the user\n");
		return 1;
	}

	printf("PASS\n");
	return 0;
}

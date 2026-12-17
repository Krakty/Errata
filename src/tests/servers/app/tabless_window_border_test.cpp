/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #9011 and #11368: the border of a
	window without a tab (a modal window, an alert) was reported as 0, so
	"screenshot -b" (and BWindow::DecoratorFrame()) left it out.

	Checks the border size of a modal and a bordered window, as the
	app_server's window info and as BWindow::DecoratorFrame() report it.
	Needs a display.
*/


#include <Application.h>
#include <Window.h>

#include <WindowInfo.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static float
info_border_size(BWindow* window)
{
	int32 count;
	int32* tokens = get_token_list(getpid(), &count);
	float border = -1;
	for (int32 i = 0; tokens != NULL && i < count; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == NULL)
			continue;
		if (strcmp(info->name, window->Title()) == 0)
			border = info->border_size;
		free(info);
	}
	free(tokens);
	return border;
}


static int
check(BWindow* window, float expectedMinimum)
{
	window->Show();
	snooze(500000);
	float border = info_border_size(window);
	window->Lock();
	BRect frame = window->Frame();
	BRect decoratorFrame = window->DecoratorFrame();
	window->Unlock();
	float decoratorBorder = frame.left - decoratorFrame.left;
	printf("%s: window info border %g, DecoratorFrame() border %g\n",
		window->Title(), border, decoratorBorder);
	if (border < expectedMinimum || decoratorBorder < expectedMinimum) {
		printf("FAIL: the border of \"%s\" is missing\n", window->Title());
		return 1;
	}
	return 0;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.RenkuOS-tabless-border-test");

	int failures = 0;
	failures += check(new BWindow(BRect(100, 100, 400, 200), "modal window",
		B_MODAL_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0), 1);
	failures += check(new BWindow(BRect(100, 300, 400, 400),
		"bordered window", B_BORDERED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0),
		1);
	failures += check(new BWindow(BRect(500, 100, 800, 200), "titled window",
		B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0), 1);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

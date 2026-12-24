/*
 * Copyright 2007, Haiku. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Pfeiffer
 */

#include "PictureTestApp.h"

#include <string.h>

#include "PictureTestWindow.h"

bool gRunAndQuit = false;
const char* gOnlyTests = NULL;

int main(int argc, char** argv)
{
	// "--run [text]": run all tests (those with the text in their name)
	// at once, print each result, and quit
	gRunAndQuit = argc > 1 && strcmp(argv[1], "--run") == 0;
	if (gRunAndQuit && argc > 2)
		gOnlyTests = argv[2];

	PictureTestApp app;
	app.Run();
	return 0;
}

PictureTestApp::PictureTestApp()
	: Inherited(APPLICATION_SIGNATURE)
{
}

void PictureTestApp::ReadyToRun()
{
	PictureTestWindow * window = new PictureTestWindow();
	window->Show();
	if (gRunAndQuit)
		window->PostMessage(PictureTestWindow::kMsgRunTests);
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Ticket #3753: a title set by the shell (OSC 2) while its Terminal tab is
	inactive was lost: the tab's view is detached then, TerminalBuffer has no
	listener, and SetTitle() dropped the title. It has to be delivered once
	the view is attached again (the listener is set).
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Handler.h>
#include <Looper.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <String.h>

#include "TermApp.h"
#include "TermConst.h"
#include "TerminalBuffer.h"


// TerminalBuffer::Init() copies the default palette from TermApp; the rest
// of TermApp isn't needed.
rgb_color TermApp::fDefaultPalette[kTermColorCount];


class TitleHandler : public BHandler {
public:
	TitleHandler()
		:
		BHandler("title handler"),
		fReceived(create_sem(0, "title received"))
	{
	}

	~TitleHandler()
	{
		delete_sem(fReceived);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == MSG_SET_TERMINAL_TITLE) {
			const char* title;
			if (message->FindString("title", &title) == B_OK)
				fTitle = title;
			release_sem(fReceived);
			return;
		}
		BHandler::MessageReceived(message);
	}

	bool WaitForTitle(bigtime_t timeout)
	{
		return acquire_sem_etc(fReceived, 1, B_RELATIVE_TIMEOUT, timeout)
			== B_OK;
	}

	BString	fTitle;
	sem_id	fReceived;
};


int
main()
{
	BApplication app("application/x-vnd.Haiku-TerminalTitleWhileDetachedTest");

	TerminalBuffer buffer;
	if (buffer.Init(80, 25, 100) != B_OK) {
		fprintf(stderr, "FAIL: TerminalBuffer::Init() failed\n");
		return 1;
	}

	BLooper* looper = new BLooper("listener");
	TitleHandler* handler = new TitleHandler;
	looper->AddHandler(handler);
	looper->Run();

	int status = 0;

	// attached: the title is delivered at once
	buffer.Lock();
	buffer.SetListener(BMessenger(handler));
	buffer.SetTitle("first title");
	buffer.Unlock();
	if (!handler->WaitForTitle(2000000) || handler->fTitle != "first title") {
		printf("FAIL: title set while attached was not delivered\n");
		status = 1;
	} else
		printf("ok: title set while attached: \"%s\"\n",
			handler->fTitle.String());

	// detached (inactive tab): set the title, then attach again
	buffer.Lock();
	buffer.UnsetListener();
	buffer.SetTitle("New Title");
	buffer.Unlock();

	buffer.Lock();
	buffer.SetListener(BMessenger(handler));
	buffer.Unlock();

	if (!handler->WaitForTitle(2000000)) {
		printf("FAIL: title set while detached was lost (still \"%s\")\n",
			handler->fTitle.String());
		status = 1;
	} else if (handler->fTitle != "New Title") {
		printf("FAIL: got title \"%s\", expected \"New Title\"\n",
			handler->fTitle.String());
		status = 1;
	} else
		printf("ok: title set while detached delivered on attach: \"%s\"\n",
			handler->fTitle.String());

	// it is delivered only once
	buffer.Lock();
	buffer.UnsetListener();
	buffer.SetListener(BMessenger(handler));
	buffer.Unlock();
	if (handler->WaitForTitle(500000)) {
		printf("FAIL: the pending title was delivered twice\n");
		status = 1;
	}

	if (looper->Lock())
		looper->Quit();

	printf(status == 0 ? "PASS\n" : "FAIL\n");
	return status;
}

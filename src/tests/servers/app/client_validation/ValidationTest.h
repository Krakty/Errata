/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VALIDATION_TEST_H
#define VALIDATION_TEST_H

/*!	Shared by the tests in this directory. Each of them is an ordinary
	application that hands the app_server inconsistent arguments through the
	public API (or, where the API cannot produce them, through its own
	window's link), and then checks that the app_server is still the same
	team as before and that its own window and application still get
	answers from it.

	A test passes its case to run_validation_test(), which opens a window,
	waits until the view was drawn once (so that the server does not drop
	the drawing commands as invisible), calls the case with the window
	locked, and reports. The case and the checks after it run in a thread
	of their own with a time limit, because a server that hangs never
	answers.
*/


#include <Application.h>
#include <Bitmap.h>
#include <DataIO.h>
#include <Font.h>
#include <OS.h>
#include <Picture.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>


typedef bool (*validation_case)(BWindow* window, BView* view);
	// returns whether the server treated the arguments as expected, where
	// the test can tell (it prints the reason when it returns false)


static inline team_id
find_app_server()
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, "/servers/app_server") != NULL)
			return info.team;
	}
	return -1;
}


/*!	Builds the data of a BPicture as a program could read it from a file.
*/
class PictureData {
public:
	void Op(uint16 op, const void* data = NULL, uint32 size = 0)
	{
		fOps.Write(&op, sizeof(op));
		fOps.Write(&size, sizeof(size));
		if (size > 0)
			fOps.Write(data, size);
	}

	template<typename Type>
	void Add(BMallocIO& to, const Type& value)
	{
		to.Write(&value, sizeof(Type));
	}

	//!	Uploads the data to the app_server.
	status_t Unflatten(BPicture& picture)
	{
		BMallocIO flat;
		int32 header[3] = { 2, 0, 0 };
			// magic, magic, no nested pictures
		flat.Write(header, sizeof(header));
		int32 size = fOps.BufferLength();
		flat.Write(&size, sizeof(size));
		flat.Write(fOps.Buffer(), size);
		flat.Seek(0, SEEK_SET);
		return picture.Unflatten(&flat);
	}

private:
	BMallocIO	fOps;
};


/*!	Returns the color that is on screen at \a where in \a view (the window
	must be locked).
*/
static inline rgb_color
view_pixel(BView* view, BPoint where)
{
	view->Sync();
	snooze(300000);
		// let the frame reach the screen

	rgb_color color = { 0, 0, 0, 0 };
	BPoint onScreen = view->ConvertToScreen(where);
	BRect rect(onScreen, onScreen);
	BBitmap bitmap(BRect(0, 0, 0, 0), B_RGB32);
	if (BScreen(view->Window()).ReadBitmap(&bitmap, false, &rect) == B_OK) {
		const uint8* bits = (const uint8*)bitmap.Bits();
		color.red = bits[2];
		color.green = bits[1];
		color.blue = bits[0];
		color.alpha = 255;
	}
	return color;
}


class ValidationView : public BView {
public:
	ValidationView(BRect frame, sem_id drawn)
		:
		BView(frame, "validation", B_FOLLOW_ALL, B_WILL_DRAW),
		fDrawn(drawn)
	{
		SetViewColor(255, 255, 255);
	}

	virtual void Draw(BRect updateRect)
	{
		release_sem(fDrawn);
	}

	/*!	Has the whole view redrawn, and waits until that was done. The
		app_server draws the background of a view (its view bitmap) when
		the window's thread begins the update, so the window, which must
		be locked, is unlocked meanwhile.
		Returns whether the view was drawn within ten seconds.
	*/
	bool Redraw()
	{
		while (acquire_sem_etc(fDrawn, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
			;

		Invalidate();
		Sync();
		Window()->Unlock();
		status_t status = acquire_sem_etc(fDrawn, 1, B_RELATIVE_TIMEOUT,
			10000000);
		snooze(100000);
			// let the update end
		Window()->Lock();
		Sync();
		return status == B_OK;
	}

private:
	sem_id	fDrawn;
};


struct validation_run {
	validation_case	test;
	BWindow*		window;
	BView*			view;
	bool			handled;
	bool			windowAnswers;
	bool			appAnswers;
};


static inline status_t
validation_thread(void* data)
{
	validation_run* run = (validation_run*)data;

	if (!run->window->Lock())
		return B_ERROR;
	run->handled = run->test(run->window, run->view);
	run->view->Sync();

	// the window's own thread in the server
	run->view->SetHighColor(0, 128, 0);
	run->view->FillRect(run->view->Bounds());
	run->view->Sync();
	BPoint where;
	uint32 buttons;
	run->view->GetMouse(&where, &buttons, false);
	run->windowAnswers = true;
	run->window->Unlock();

	// the application's thread in the server
	BFont font(be_plain_font);
	run->appAnswers = font.StringWidth("still there") > 0;
	return B_OK;
}


static inline int
run_validation_test(const char* name, validation_case test,
	bigtime_t limit = 30000000)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	BApplication app("application/x-vnd.Errata-app-server-validation-test");

	team_id serverBefore = find_app_server();
	if (serverBefore < 0) {
		printf("FAIL: %s: no app_server team found\n", name);
		return 1;
	}

	sem_id drawn = create_sem(0, "drawn");
	BWindow* window = new BWindow(BRect(60, 60, 359, 259), name,
		B_TITLED_WINDOW, B_NOT_CLOSABLE);
	BView* view = new ValidationView(window->Bounds(), drawn);
	window->AddChild(view);
	window->Show();
	if (acquire_sem_etc(drawn, 1, B_RELATIVE_TIMEOUT, 20000000) != B_OK) {
		printf("FAIL: %s: the window was not drawn\n", name);
		return 1;
	}

	validation_run run = { test, window, view, false, false, false };
	thread_id thread = spawn_thread(validation_thread, "validation case",
		B_NORMAL_PRIORITY, &run);
	resume_thread(thread);

	bigtime_t end = system_time() + limit;
	thread_info threadInfo;
	while (get_thread_info(thread, &threadInfo) == B_OK
		&& system_time() < end) {
		snooze(100000);
	}
	bool finished = get_thread_info(thread, &threadInfo) != B_OK;

	team_id serverAfter = find_app_server();
	team_info teamInfo;
	bool sameServer = serverAfter == serverBefore
		&& get_team_info(serverBefore, &teamInfo) == B_OK;

	printf("%s: app_server team %" B_PRId32 " before, %" B_PRId32 " after; "
		"case %s; window %s; application %s; arguments %s\n", name,
		serverBefore, serverAfter,
		finished ? "returned" : "DID NOT RETURN",
		run.windowAnswers ? "answers" : "DOES NOT ANSWER",
		run.appAnswers ? "answers" : "DOES NOT ANSWER",
		run.handled ? "rejected or ignored" : "NOT HANDLED AS EXPECTED");

	bool pass = finished && sameServer && run.windowAnswers && run.appAnswers
		&& run.handled;
	printf("%s: %s\n", pass ? "PASS" : "FAIL", name);

	// no orderly shutdown: the server may be gone or stuck
	_exit(pass ? 0 : 1);
	return 1;
}


#endif	// VALIDATION_TEST_H

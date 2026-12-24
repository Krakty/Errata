/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	How deep a client nests things was not bounded anywhere in the
	app_server, and it walked them recursively:
	- the states of a view (PushState()), when the view is deleted and when
	  the clipping is computed;
	- pictures nested in pictures, when they are played and deleted; a
	  picture that draws its nested picture twice, in one that does the
	  same, and so on, was played 2^depth times;
	- the pictures begun in a view without being ended, when the
	  application quits.
	A view that pushes a state, or begins a picture, in every Draw() and
	forgets the other half gets there over time.

	Does each of these 100000 levels deep (40 for the doubling pictures).
	The server must survive, keep the client's pushes and pops paired, and
	refuse to nest pictures deeper than it can walk.
*/


// for the window's link to the app_server, to draw pictures that were
// uploaded without a BPicture
#define private public
#include <Window.h>
#undef private

#include "ValidationTest.h"

#include <AppServerLink.h>
#include <PictureProtocol.h>
#include <PortLink.h>
#include <Region.h>
#include <ServerProtocol.h>

#include <stdlib.h>


static const int32 kDepth = 100000;
static const char* sProgram;


static status_t
create_picture(int32 nestedToken, const void* data, int32 size, int32& token)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_CREATE_PICTURE);
	if (nestedToken >= 0) {
		link.Attach<int32>(1);
		link.Attach<int32>(nestedToken);
	} else
		link.Attach<int32>(0);
	link.Attach<int32>(size);
	link.Attach(data, size);

	int32 code = B_ERROR;
	status_t status = link.FlushWithReply(code);
	if (status == B_OK)
		status = code;
	if (status == B_OK)
		status = link.Read<int32>(&token);
	return status;
}


static void
delete_picture(int32 token)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_DELETE_PICTURE);
	link.Attach<int32>(token);
	link.Flush();
}


static void
draw_picture(BWindow* window, BView* view, int32 token)
{
	view->SetPenSize(1);
		// makes the view the current one of the link
	window->fLink->StartMessage(AS_VIEW_DRAW_PICTURE);
	window->fLink->Attach<int32>(token);
	window->fLink->Attach<BPoint>(BPoint(0, 0));
	window->fLink->Flush();
	view->Sync();
}


static bool
state_stack_case(BWindow* window, BView* view)
{
	bool ok = true;

	// pushes and pops stay paired beyond what the server keeps
	view->SetHighColor(255, 0, 0);
	view->SetPenSize(3);
	for (int32 i = 0; i < kDepth; i++)
		view->PushState();
	view->SetHighColor(0, 0, 255);
	view->SetPenSize(7);
	BRegion region;
	region.Set(BRect(0, 0, 50, 50));
	view->ConstrainClippingRegion(&region);
	view->FillRect(view->Bounds());
	view->Sync();
	for (int32 i = 0; i < kDepth; i++)
		view->PopState();
	view->Sync();
	rgb_color color = view->HighColor();
	if (color.red != 255 || color.blue != 0 || view->PenSize() != 3) {
		printf("after as many pops as pushes: high color %d %d %d, pen "
			"size %g\n", color.red, color.green, color.blue, view->PenSize());
		ok = false;
	}

	// a window that is closed with a deep stack of states
	BWindow* other = new BWindow(BRect(400, 60, 500, 160), "states",
		B_TITLED_WINDOW, 0);
	BView* otherView = new BView(other->Bounds(), "states", B_FOLLOW_ALL,
		B_WILL_DRAW);
	other->AddChild(otherView);
	other->Show();
	other->Lock();
	for (int32 i = 0; i < kDepth; i++) {
		otherView->PushState();
		if (i % 1000 == 0) {
			BRegion clipping;
	clipping.Set(BRect(0, 0, 90 - i / 2000, 90));
			otherView->ConstrainClippingRegion(&clipping);
		}
	}
	otherView->FillRect(otherView->Bounds());
	otherView->Sync();
	other->Quit();
	snooze(500000);

	return ok;
}


static bool
nested_pictures_case(BWindow* window, BView* view)
{
	bool ok = true;

	// one fill
	BMallocIO fill;
	uint16 op = B_PIC_FILL_RECT;
	uint32 size = sizeof(BRect);
	BRect rect(0, 0, 20, 20);
	fill.Write(&op, sizeof(op));
	fill.Write(&size, sizeof(size));
	fill.Write(&rect, sizeof(rect));

	// a chain: each picture has the one before nested in it
	int32* tokens = (int32*)malloc(kDepth * sizeof(int32));
	int32 created = 0;
	int32 previous = -1;
	for (; created < kDepth; created++) {
		if (create_picture(previous, fill.Buffer(), fill.BufferLength(),
				tokens[created]) != B_OK) {
			break;
		}
		previous = tokens[created];
	}
	printf("pictures nested in each other before the server refused: %"
		B_PRId32 "\n", created);
	if (created == kDepth) {
		printf("no limit to the nesting of pictures\n");
		ok = false;
	}
	if (created > 0)
		draw_picture(window, view, tokens[created - 1]);
	// the inner ones first, so that the outermost one holds the last
	// reference to all of them
	for (int32 i = 0; i < created; i++)
		delete_picture(tokens[i]);
	view->Sync();

	// a picture that draws its nested picture twice, 40 levels deep
	BMallocIO twice;
	op = B_PIC_DRAW_PICTURE;
	size = sizeof(BPoint) + sizeof(int32);
	BPoint where(0, 0);
	int32 index = 0;
	for (int32 i = 0; i < 2; i++) {
		twice.Write(&op, sizeof(op));
		twice.Write(&size, sizeof(size));
		twice.Write(&where, sizeof(where));
		twice.Write(&index, sizeof(index));
	}
	created = 0;
	previous = -1;
	for (; created < 40; created++) {
		const BMallocIO& data = created == 0 ? fill : twice;
		if (create_picture(previous, data.Buffer(), data.BufferLength(),
				tokens[created]) != B_OK) {
			break;
		}
		previous = tokens[created];
	}
	if (created > 0)
		draw_picture(window, view, tokens[created - 1]);
	for (int32 i = 0; i < created; i++)
		delete_picture(tokens[i]);
	view->Sync();
	free(tokens);

	return ok;
}


static bool
nesting_case(BWindow* window, BView* view)
{
	bool ok = state_stack_case(window, view);
	ok &= nested_pictures_case(window, view);

	// another program that begins pictures without ending them, and quits
	char command[B_PATH_NAME_LENGTH + 32];
	snprintf(command, sizeof(command), "%s --begin-pictures", sProgram);
	window->Unlock();
	int result = system(command);
	window->Lock();
	if (result != 0) {
		printf("the program that begins pictures failed: %d\n", result);
		ok = false;
	}
	// the server deletes its pictures once it is gone
	snooze(5000000);

	return ok;
}


static int
begin_pictures()
{
	BApplication app("application/x-vnd.Errata-app-server-validation-child");
	BWindow* window = new BWindow(BRect(400, 200, 500, 300), "pictures",
		B_TITLED_WINDOW, 0);
	BView* view = new BView(window->Bounds(), "pictures", B_FOLLOW_ALL,
		B_WILL_DRAW);
	window->AddChild(view);
	window->Show();
	window->Lock();
	for (int32 i = 0; i < kDepth; i++)
		view->BeginPicture(new BPicture);
	view->Sync();
	// quit without ending any of them
	_exit(0);
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--begin-pictures") == 0)
		return begin_pictures();

	sProgram = argv[0];
	return run_validation_test("nesting_depth_test", nesting_case,
		600000000);
}

/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The ratings of a package are RatingItemViews (a name, a context line
	and a wrapped TextView comment) in a ScrollableGroupView inside a
	GeneralContentScrollView. The vertical scroll bar must reach the end
	of the last item, at any width of the window (#16926: "comments view
	doesn't scroll to the bottom").

	This program builds that view hierarchy with comments of different
	lengths, resizes the window to a few widths and checks after each
	layout that the scroll range covers all items. Run it in a desktop
	session; it prints PASS or FAIL and exits 0 or 1.
*/


#include <Application.h>
#include <GroupLayout.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <ScrollBar.h>
#include <SpaceLayoutItem.h>
#include <StringView.h>
#include <Window.h>

#include <stdio.h>

#include "GeneralContentScrollView.h"
#include "ScrollableGroupView.h"
#include "TextView.h"


static const int32 kItemCount = 20;
static const float kWidths[] = { 300, 700, 400, 1000, 350 };
static int sResult = 0;


static BView*
create_item(int32 index)
{
	// same structure as RatingItemView in PackageInfoView.cpp
	BGroupView* item = new BGroupView(B_HORIZONTAL, 0.0f);
	BGroupLayout* verticalGroup = new BGroupLayout(B_VERTICAL, 0.0f);
	item->GroupLayout()->AddItem(verticalGroup);

	BString name;
	name.SetToFormat("user %" B_PRId32, index);
	verticalGroup->AddView(new BStringView("name", name));

	BString comment;
	for (int32 i = 0; i <= (index * 7) % 23; i++)
		comment << "This is a comment that wraps over several lines. ";
	TextView* textView = new TextView("rating-text");
	textView->SetText(comment);
	verticalGroup->AddItem(BSpaceLayoutItem::CreateVerticalStrut(8.0f));
	verticalGroup->AddView(textView);
	verticalGroup->AddItem(BSpaceLayoutItem::CreateVerticalStrut(8.0f));
	verticalGroup->SetInsets(B_USE_DEFAULT_SPACING);
	return item;
}


class TestWindow : public BWindow {
public:
	TestWindow()
		:
		BWindow(BRect(50, 50, 350, 350), "ScrollableGroupView test",
			B_TITLED_WINDOW, B_AUTO_UPDATE_SIZE_LIMITS),
		fStep(0)
	{
		fGroupView = new ScrollableGroupView();
		BScrollView* scrollView
			= new GeneralContentScrollView("scroll view", fGroupView);
		scrollView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNLIMITED));

		for (int32 i = kItemCount - 1; i >= 0; i--)
			fGroupView->GroupLayout()->AddView(0, create_item(i));

		BLayoutBuilder::Group<>(this, B_VERTICAL, 0.0f)
			.Add(scrollView);
		// The window is too small for the items in any case.
		SetSizeLimits(100, 2000, 100, 2000);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != 'step') {
			BWindow::MessageReceived(message);
			return;
		}

		if (fStep > 0)
			_Check(kWidths[fStep - 1]);

		if (fStep == sizeof(kWidths) / sizeof(kWidths[0])) {
			printf(sResult == 0 ? "PASS\n" : "FAIL\n");
			fflush(stdout);
			be_app->PostMessage(B_QUIT_REQUESTED);
			return;
		}

		ResizeTo(kWidths[fStep], 300);
		fStep++;
		// check once the resize has been laid out
		BMessage step('step');
		PostMessage(&step);
	}

private:
	void _Check(float width)
	{
		Layout(false);

		BLayoutItem* lastItem = fGroupView->GroupLayout()->ItemAt(kItemCount - 1);
		BScrollBar* scrollBar = fGroupView->ScrollBar(B_VERTICAL);
		float min, max;
		scrollBar->GetRange(&min, &max);

		// The end of the last item, at the top of the scroll range, must be
		// visible: its bottom - range max <= visible height.
		float contentBottom = lastItem->Frame().bottom - fGroupView->Bounds().top;
		float needed = contentBottom - fGroupView->Bounds().Height();
		bool ok = max + 1.0f >= needed;
		printf("width %4.0f: last item ends at %6.1f, view height %5.1f, "
			"scroll range max %6.1f, needs %6.1f: %s\n", width, contentBottom,
			fGroupView->Bounds().Height(), max, needed, ok ? "ok" : "CUT");
		if (!ok)
			sResult = 1;
	}

	ScrollableGroupView*	fGroupView;
	int32					fStep;
};


class TestApp : public BApplication {
public:
	TestApp()
		:
		BApplication("application/x-vnd.RenkuOS-ScrollableGroupViewTest")
	{
	}

	virtual void ReadyToRun()
	{
		TestWindow* window = new TestWindow();
		window->Show();
		window->PostMessage('step');
	}
};


int
main()
{
	TestApp app;
	app.Run();
	return sResult;
}

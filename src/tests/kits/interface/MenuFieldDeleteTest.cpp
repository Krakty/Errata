/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	Haiku ticket #4846: a BMenuField deleted by the window thread right after
	its menu was used, as when the message of one of its items removes it.
	The menu field's "_m_task_" thread and the menu bar's "menu_tracking"
	thread lock the window from time to time; the destructors waited for
	them while the window thread held that lock, and the window hung.

	Each round, in the window thread, clicks the menu field, gives its
	threads time to wait for the window lock, then removes and deletes the
	view that holds it and creates a new one. A round that does not finish
	within five seconds counts as a hang.

	With "open", the menu is opened with the space key instead, and is still
	open when the menu field is deleted.

	Usage: MenuFieldDeleteTest [rounds [open]]
*/


#include <Application.h>
#include <Menu.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const uint32 kRound = 'rund';
static const bigtime_t kRoundTimeout = 5000000;
static bool sOpenMenu = false;


class TestWindow : public BWindow {
public:
	TestWindow(sem_id done)
		:
		BWindow(BRect(200, 200, 400, 400), "MenuFieldDeleteTest",
			B_TITLED_WINDOW, B_ASYNCHRONOUS_CONTROLS),
		fDone(done)
	{
		_CreateView();
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kRound) {
			BWindow::MessageReceived(message);
			return;
		}

		BView* container = FindView("container");
		BMenuField* field = dynamic_cast<BMenuField*>(FindView("field"));
		if (container != NULL && field != NULL) {
			if (sOpenMenu) {
				// as the space key does: the menu stays open
				field->KeyDown(" ", 1);
			} else
				field->MouseDown(BPoint(field->Divider() + 10, 10));
			// let the menu threads start and wait for our lock, as when an
			// item's message is handled
			snooze(50000);
			container->RemoveSelf();
			delete container;
		}
		_CreateView();
		release_sem(fDone);
	}

private:
	void _CreateView()
	{
		BView* container = new BView(Bounds(), "container",
			B_FOLLOW_ALL_SIDES, 0);
		AddChild(container);

		BMenu* menu = new BMenu("Menu");
		menu->AddItem(new BMenuItem("Go", new BMessage('MiGo')));
		container->AddChild(new BMenuField(BRect(0, 0, 200, 30), "field",
			"Field", menu));
	}

private:
	sem_id		fDone;
};


class TestApp : public BApplication {
public:
	TestApp(int rounds)
		:
		BApplication("application/x-vnd.Haiku-MenuFieldDeleteTest"),
		fRounds(rounds)
	{
		fDone = create_sem(0, "round done");
	}

	virtual void ReadyToRun()
	{
		fWindow = new TestWindow(fDone);
		fWindow->Show();
		resume_thread(spawn_thread(_Driver, "driver", B_NORMAL_PRIORITY,
			this));
	}

private:
	static int32 _Driver(void* data)
	{
		TestApp* app = static_cast<TestApp*>(data);
		for (int round = 1; round <= app->fRounds; round++) {
			app->fWindow->PostMessage(kRound);
			if (acquire_sem_etc(app->fDone, 1, B_RELATIVE_TIMEOUT,
					kRoundTimeout) != B_OK) {
				printf("FAIL: round %d of %d: the window did not delete the "
					"menu field within %d s\n", round, app->fRounds,
					(int)(kRoundTimeout / 1000000));
				fflush(stdout);
				_exit(1);
			}
			snooze(20000);
		}
		printf("PASS: %d rounds%s, the window deleted the menu field every "
			"time\n", app->fRounds, sOpenMenu ? " with the menu open" : "");
		fflush(stdout);
		_exit(0);
		return 0;
	}

private:
	TestWindow*	fWindow;
	sem_id		fDone;
	int			fRounds;
};


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 20;
	sOpenMenu = argc > 2 && strcmp(argv[2], "open") == 0;
	TestApp app(rounds);
	app.Run();
	return 0;
}

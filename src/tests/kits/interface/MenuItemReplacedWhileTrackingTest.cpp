/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #18721 and #15752: BMenu::_Track()
	kept the item under the pointer across UnlockLooper() and snooze(), and
	looked at item->Submenu()->Window() without the lock. A menu that
	replaces its items while it is open (ProcessController, the Wi-Fi list
	in Network) made the tracking thread use a deleted item, as long as the
	pointer did not move.

	Opens a pop-up menu under the resting pointer whose first item has a
	submenu, and replaces that item every 10 ms from the menu's own thread.
	Run under the guarded heap (LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=g):
	the test passes when it is still alive after 6 seconds.
*/


#include <Application.h>
#include <Menu.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <PopUpMenu.h>

#include <stdio.h>
#include <unistd.h>


static const uint32 kMsgReplace = 'repl';


class ChangingMenu : public BPopUpMenu {
public:
	ChangingMenu()
		:
		BPopUpMenu("changing", false, false),
		fReplaced(0)
	{
		AddItem(_SubmenuItem());
		AddItem(new BMenuItem("Other", NULL));
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != kMsgReplace) {
			BPopUpMenu::MessageReceived(message);
			return;
		}

		delete RemoveItem((int32)0);
		AddItem(_SubmenuItem(), 0);
		fReplaced++;
	}

	int32 Replaced() const
	{
		return fReplaced;
	}

private:
	BMenuItem* _SubmenuItem()
	{
		BMenu* submenu = new BMenu("Sub");
		submenu->AddItem(new BMenuItem("Inner", NULL));
		return new BMenuItem(submenu);
	}

	int32	fReplaced;
};


static ChangingMenu* sMenu;


static status_t
replace_items(void*)
{
	// wait until the menu is open in its own window
	BMessenger messenger;
	for (int i = 0; i < 200; i++) {
		snooze(20000);
		if (sMenu->LockLooper()) {
			messenger = BMessenger(sMenu);
			sMenu->UnlockLooper();
			break;
		}
	}
	if (!messenger.IsValid()) {
		printf("FAIL: the menu did not open\n");
		_exit(1);
	}

	BMessage replace(kMsgReplace);
	BMessageRunner runner(messenger, &replace, 10000);
	snooze(6000000);

	int32 replaced = sMenu->Replaced();
	printf("%s: the item was replaced %d times while the menu tracked\n",
		replaced > 100 ? "PASS" : "FAIL", (int)replaced);
	_exit(replaced > 100 ? 0 : 1);
	return B_OK;
}


class App : public BApplication {
public:
	App()
		:
		BApplication("application/x-vnd.RenkuOS-menu-item-replaced-test")
	{
	}

	virtual void ReadyToRun()
	{
		resume_thread(spawn_thread(&_Track, "track", B_NORMAL_PRIORITY,
			NULL));
	}

private:
	static status_t _Track(void*)
	{
		BPoint where;
		uint32 buttons;
		get_mouse(&where, &buttons);

		sMenu = new ChangingMenu;
		resume_thread(spawn_thread(&replace_items, "replace",
			B_NORMAL_PRIORITY, NULL));

		// put the first item, which has the submenu, under the pointer
		sMenu->Go(where - BPoint(5, 5), false, true, false);
		return B_OK;
	}
};


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	App app;
	app.Run();
	return 0;
}

/*
 * Copyright 2010, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Clemens Zeidler <haiku@clemens-zeidler.de>
 */


#include "WindowStack.h"

#include <new>

#include <Window.h>

#include <ApplicationPrivate.h>
#include <MessengerPrivate.h>
#include <PortLink.h>
#include <ServerProtocol.h>

#include "StackAndTilePrivate.h"


using namespace BPrivate;


namespace {

/*!	Locks the window whose app_server link a BWindowStack uses, if that
	window still exists, for as long as the locker lives.
*/
class StackWindowLocker {
public:
	StackWindowLocker(const BMessenger* messenger)
		:
		fWindow(NULL)
	{
		if (messenger == NULL || !messenger->LockTarget())
			return;

		BLooper* looper = NULL;
		messenger->Target(&looper);
		fWindow = dynamic_cast<BWindow*>(looper);
		if (fWindow == NULL && looper != NULL)
			looper->Unlock();
	}

	~StackWindowLocker()
	{
		if (fWindow != NULL)
			fWindow->Unlock();
	}

	BWindow* Window() const
	{
		return fWindow;
	}

private:
	BWindow*	fWindow;
};

}	// namespace


// The stack talks to the app_server through the link of the window it was
// created for. That window may quit while the stack is still in use, so
// keep a messenger to it instead of its link, and lock it for every call.


BWindowStack::BWindowStack(BWindow* window)
	:
	fWindow(new(std::nothrow) BMessenger(window))
{
}


BWindowStack::~BWindowStack()
{
	delete fWindow;
}


status_t
BWindowStack::AddWindow(const BWindow* window)
{
	BMessenger messenger(window);
	return AddWindow(messenger);
}


status_t
BWindowStack::AddWindow(const BMessenger& window)
{
	return AddWindowAt(window, -1);
}


status_t
BWindowStack::AddWindowAt(const BWindow* window, int32 position)
{
	BMessenger messenger(window);
	return AddWindowAt(messenger, position);
}


status_t
BWindowStack::AddWindowAt(const BMessenger& window, int32 position)
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return B_BAD_VALUE;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kAddWindowToStack);
	_AttachMessenger(link, window);
	link->Attach<int32>(position);

	int32 code = B_ERROR;
	status_t status = link->FlushWithReply(code);
	if (status != B_OK)
		return status;

	return code;
}


status_t
BWindowStack::RemoveWindow(const BWindow* window)
{
	BMessenger messenger(window);
	return RemoveWindow(messenger);
}


status_t
BWindowStack::RemoveWindow(const BMessenger& window)
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return B_BAD_VALUE;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kRemoveWindowFromStack);
	_AttachMessenger(link, window);

	if (link->Flush() != B_OK)
		return B_ERROR;

	return B_OK;
}


status_t
BWindowStack::RemoveWindowAt(int32 position, BMessenger* window)
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return B_BAD_VALUE;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kRemoveWindowFromStackAt);
	link->Attach<int32>(position);

	int32 code = B_ERROR;
	status_t status = link->FlushWithReply(code);
	if (status != B_OK)
		return status;
	if (code != B_OK)
		return code;

	if (window == NULL)
		return B_OK;

	return _ReadMessenger(link, *window);
}


int32
BWindowStack::CountWindows()
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return -1;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kCountWindowsOnStack);

	int32 code = B_ERROR;
	link->FlushWithReply(code);
	if (code != B_OK)
		return -1;

	int32 count;
	if (link->Read<int32>(&count) != B_OK)
		return -1;

	return count;
}


status_t
BWindowStack::WindowAt(int32 position, BMessenger& messenger)
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return B_BAD_VALUE;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kWindowOnStackAt);
	link->Attach<int32>(position);

	int32 code = B_ERROR;
	link->FlushWithReply(code);
	if (code != B_OK)
		return code;

	return _ReadMessenger(link, messenger);
}


bool
BWindowStack::HasWindow(const BWindow* window)
{
	BMessenger messenger(window);
	return HasWindow(messenger);
}


bool
BWindowStack::HasWindow(const BMessenger& window)
{
	StackWindowLocker locker(fWindow);
	if (locker.Window() == NULL)
		return false;
	PortLink* link = locker.Window()->fLink;

	_StartMessage(link, kStackHasWindow);
	_AttachMessenger(link, window);

	int32 code = B_ERROR;
	link->FlushWithReply(code);
	if (code != B_OK)
		return false;

	bool hasWindow;
	if (link->Read<bool>(&hasWindow) != B_OK)
		return false;

	return hasWindow;
}


status_t
BWindowStack::_AttachMessenger(PortLink* link, const BMessenger& window)
{
	BMessenger::Private messengerPrivate(const_cast<BMessenger&>(window));
	link->Attach<port_id>(messengerPrivate.Port());
	link->Attach<int32>(messengerPrivate.Token());
	return link->Attach<team_id>(messengerPrivate.Team());
}


status_t
BWindowStack::_ReadMessenger(PortLink* link, BMessenger& window)
{
	port_id port;
	int32 token;
	team_id team;
	link->Read<port_id>(&port);
	link->Read<int32>(&token);
	status_t status = link->Read<team_id>(&team);
	if (status != B_OK)
		return status;
	BMessenger::Private messengerPrivate(window);
	messengerPrivate.SetTo(team, port, token);
	return B_OK;
}


status_t
BWindowStack::_StartMessage(PortLink* link, int32 what)
{
	link->StartMessage(AS_TALK_TO_DESKTOP_LISTENER);
	link->Attach<int32>(kMagicSATIdentifier);
	link->Attach<int32>(kStacking);
	return link->Attach<int32>(what);
}

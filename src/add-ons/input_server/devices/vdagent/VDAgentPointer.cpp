/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * The pointer of a SPICE client, as the SPICE agent (vdagent) receives it:
 * in the client mouse mode the host sends the absolute pointer position and
 * the buttons to the agent instead of to an emulated tablet. The agent
 * passes them on through a port, and this device turns them into mouse
 * events, the way a tablet does.
 */


#include <new>
#include <stdio.h>
#include <string.h>

#include <InputServerDevice.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <OS.h>

#include <vdagent_pointer.h>


class VDAgentPointer : public BInputServerDevice {
public:
								VDAgentPointer();
	virtual						~VDAgentPointer();

	virtual	status_t			InitCheck();
	virtual	status_t			Start(const char* name, void* cookie);
	virtual	status_t			Stop(const char* name, void* cookie);
	virtual	status_t			Control(const char* name, void* cookie,
									uint32 command, BMessage* message);

private:
	static	status_t			_ThreadEntry(void* data);
			void				_Run();
			void				_Handle(const vdagent_pointer_event& event);
			BMessage*			_NewMessage(uint32 what, bigtime_t when);

private:
			input_device_ref	fRef;
			port_id				fPort;
			thread_id			fThread;
			vdagent_pointer_event fState;
			bigtime_t			fClickSpeed;
			bigtime_t			fLastClick;
			int32				fLastClickButton;
			int32				fClicks;
};


static char sDeviceName[] = "SPICE Agent Pointer";


VDAgentPointer::VDAgentPointer()
	:
	fPort(-1),
	fThread(-1),
	fClickSpeed(500000),
	fLastClick(0),
	fLastClickButton(-1),
	fClicks(0)
{
	memset(&fState, 0, sizeof(fState));
	fRef.name = sDeviceName;
	fRef.type = B_POINTING_DEVICE;
	fRef.cookie = this;
}


VDAgentPointer::~VDAgentPointer()
{
	Stop(sDeviceName, this);
}


status_t
VDAgentPointer::InitCheck()
{
	input_device_ref* devices[] = { &fRef, NULL };
	return RegisterDevices(devices);
}


status_t
VDAgentPointer::Start(const char* name, void* cookie)
{
	if (fThread >= 0)
		return B_OK;

	get_click_speed(sDeviceName, &fClickSpeed);

	fPort = create_port(64, VDAGENT_POINTER_PORT_NAME);
	if (fPort < 0)
		return fPort;

	fThread = spawn_thread(_ThreadEntry, "vdagent pointer",
		B_URGENT_DISPLAY_PRIORITY, this);
	if (fThread < 0) {
		delete_port(fPort);
		fPort = -1;
		return fThread;
	}
	resume_thread(fThread);
	return B_OK;
}


status_t
VDAgentPointer::Stop(const char* name, void* cookie)
{
	if (fThread < 0)
		return B_OK;

	delete_port(fPort);
		// ends the thread
	status_t result;
	wait_for_thread(fThread, &result);
	fThread = -1;
	fPort = -1;
	return B_OK;
}


status_t
VDAgentPointer::Control(const char* name, void* cookie, uint32 command,
	BMessage* message)
{
	if (command == B_CLICK_SPEED_CHANGED)
		get_click_speed(sDeviceName, &fClickSpeed);
	return B_OK;
}


status_t
VDAgentPointer::_ThreadEntry(void* data)
{
	((VDAgentPointer*)data)->_Run();
	return B_OK;
}


void
VDAgentPointer::_Run()
{
	while (true) {
		vdagent_pointer_event event;
		int32 code;
		ssize_t size = read_port(fPort, &code, &event, sizeof(event));
		if (size == B_INTERRUPTED)
			continue;
		if (size < 0)
			break;
		if (code != VDAGENT_POINTER_EVENT || size != sizeof(event))
			continue;
		_Handle(event);
	}
}


BMessage*
VDAgentPointer::_NewMessage(uint32 what, bigtime_t when)
{
	BMessage* message = new(std::nothrow) BMessage(what);
	if (message == NULL)
		return NULL;
	message->AddInt64("when", when);
	message->AddInt32("buttons", fState.buttons);
	message->AddFloat("x", fState.x);
	message->AddFloat("y", fState.y);
	message->AddFloat("be:tablet_x", fState.x);
	message->AddFloat("be:tablet_y", fState.y);
	message->AddFloat("be:tablet_pressure", fState.buttons != 0 ? 1.0f : 0.0f);
	return message;
}


void
VDAgentPointer::_Handle(const vdagent_pointer_event& event)
{
	bigtime_t when = system_time();

	float x = event.x < 0 ? 0 : event.x > 1 ? 1 : event.x;
	float y = event.y < 0 ? 0 : event.y > 1 ? 1 : event.y;
	if (x != fState.x || y != fState.y) {
		fState.x = x;
		fState.y = y;
		BMessage* message = _NewMessage(B_MOUSE_MOVED, when);
		if (message != NULL && EnqueueMessage(message) != B_OK)
			delete message;
	}

	for (int32 i = 0; i < 3; i++) {
		uint32 bit = 1U << i;
		if ((fState.buttons & bit) == (event.buttons & bit))
			continue;
		fState.buttons ^= bit;

		bool down = (fState.buttons & bit) != 0;
		BMessage* message = _NewMessage(down ? B_MOUSE_DOWN : B_MOUSE_UP,
			when);
		if (message == NULL)
			continue;
		if (down) {
			if (i == fLastClickButton && when - fLastClick <= fClickSpeed)
				fClicks++;
			else
				fClicks = 1;
			fLastClickButton = i;
			fLastClick = when;
			message->AddInt32("clicks", fClicks);
		}
		if (EnqueueMessage(message) != B_OK)
			delete message;
	}

	if (event.wheel_x != 0 || event.wheel_y != 0) {
		BMessage* message = new(std::nothrow) BMessage(B_MOUSE_WHEEL_CHANGED);
		if (message != NULL) {
			message->AddInt64("when", when);
			message->AddFloat("be:wheel_delta_x", (float)event.wheel_x);
			message->AddFloat("be:wheel_delta_y", (float)event.wheel_y);
			if (EnqueueMessage(message) != B_OK)
				delete message;
		}
	}
}


extern "C" BInputServerDevice*
instantiate_input_device()
{
	return new(std::nothrow) VDAgentPointer();
}

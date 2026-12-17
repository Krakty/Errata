/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A media add-on for media_addon_hotplug_test. Like usb_webcam without a
 * camera, it has no flavor when it is loaded: one appears, as a physical
 * input, when the file named by kPresentFile exists, and goes away with it.
 * The add-on watches for that file itself and announces the change with
 * NotifyFlavorChange(), as usb_webcam does for a camera plugged in later.
 * It writes kLoadedFile when it is loaded, so that the test can tell.
 */


#include <MediaAddOn.h>
#include <MediaDefs.h>
#include <MediaEventLooper.h>
#include <OS.h>

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hotplug_test.h"


class HotplugTestNode : public BMediaEventLooper {
public:
	HotplugTestNode(BMediaAddOn* addOn)
		:
		BMediaNode(kFlavorName),
		BMediaEventLooper(),
		fAddOn(addOn)
	{
	}

	virtual BMediaAddOn* AddOn(int32* _internalID) const
	{
		if (_internalID != NULL)
			*_internalID = 0;
		return fAddOn;
	}

protected:
	virtual void NodeRegistered()
	{
		Run();
	}

	virtual void HandleEvent(const media_timed_event* event,
		bigtime_t lateness, bool realTimeEvent)
	{
	}

private:
	BMediaAddOn*	fAddOn;
};


class HotplugTestAddOn : public BMediaAddOn {
public:
								HotplugTestAddOn(image_id image);
	virtual						~HotplugTestAddOn();

	virtual	status_t			InitCheck(const char** _failureText);
	virtual	int32				CountFlavors();
	virtual	status_t			GetFlavorAt(int32 index,
									const flavor_info** _info);
	virtual	BMediaNode*			InstantiateNodeFor(const flavor_info* info,
									BMessage* config, status_t* _error);
	virtual	status_t			GetConfigurationFor(BMediaNode* node,
									BMessage* message);
	virtual	bool				WantsAutoStart();
	virtual	status_t			AutoStart(int index, BMediaNode** _node,
									int32* _internalID, bool* _hasMore);

private:
	static	status_t			_Watch(void* data);

			flavor_info			fFlavor;
			thread_id			fThread;
	volatile bool				fQuit;
	volatile bool				fPresent;
};


HotplugTestAddOn::HotplugTestAddOn(image_id image)
	:
	BMediaAddOn(image),
	fThread(-1),
	fQuit(false),
	fPresent(false)
{
	memset(&fFlavor, 0, sizeof(fFlavor));
	fFlavor.name = (char*)kFlavorName;
	fFlavor.info = (char*)kFlavorName;
	fFlavor.kinds = B_PHYSICAL_INPUT;
		// not a producer, so the media_server never makes it a default input
	fFlavor.flavor_flags = 0;
	fFlavor.internal_id = 0;
	fFlavor.possible_count = 1;
	fFlavor.out_format_count = 0;
	fFlavor.out_formats = NULL;

	FILE* loaded = fopen(kLoadedFile, "w");
	if (loaded != NULL)
		fclose(loaded);

	fThread = spawn_thread(_Watch, "hotplug test watcher", B_LOW_PRIORITY,
		this);
	if (fThread >= 0)
		resume_thread(fThread);
}


HotplugTestAddOn::~HotplugTestAddOn()
{
	fQuit = true;
	if (fThread >= 0) {
		status_t result;
		wait_for_thread(fThread, &result);
	}
	unlink(kLoadedFile);
}


status_t
HotplugTestAddOn::InitCheck(const char** _failureText)
{
	return fThread >= 0 ? B_OK : B_ERROR;
}


int32
HotplugTestAddOn::CountFlavors()
{
	return fPresent ? 1 : 0;
}


status_t
HotplugTestAddOn::GetFlavorAt(int32 index, const flavor_info** _info)
{
	if (!fPresent || index != 0)
		return B_BAD_INDEX;
	*_info = &fFlavor;
	return B_OK;
}


BMediaNode*
HotplugTestAddOn::InstantiateNodeFor(const flavor_info* info,
	BMessage* config, status_t* _error)
{
	// Like the node of a camera, it keeps the add-on loaded while the
	// device is there.
	*_error = B_OK;
	return new HotplugTestNode(this);
}


status_t
HotplugTestAddOn::GetConfigurationFor(BMediaNode* node, BMessage* message)
{
	return B_NOT_SUPPORTED;
}


bool
HotplugTestAddOn::WantsAutoStart()
{
	return false;
}


status_t
HotplugTestAddOn::AutoStart(int index, BMediaNode** _node,
	int32* _internalID, bool* _hasMore)
{
	return B_NOT_SUPPORTED;
}


status_t
HotplugTestAddOn::_Watch(void* data)
{
	HotplugTestAddOn* addOn = (HotplugTestAddOn*)data;
	while (!addOn->fQuit) {
		struct stat st;
		bool present = stat(kPresentFile, &st) == 0;
		if (present != addOn->fPresent) {
			addOn->fPresent = present;
			addOn->NotifyFlavorChange();
		}
		snooze(100000);
	}
	return B_OK;
}


extern "C" BMediaAddOn*
make_media_addon(image_id image)
{
	return new HotplugTestAddOn(image);
}

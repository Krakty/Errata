/*
 * Copyright 2000-2008 Ingo Weinhold <ingo_weinhold@gmx.de> All rights reserved.
 * Distributed under the terms of the MIT license.
 */
#include "VideoTarget.h"

#include <OS.h>


VideoTarget::VideoTarget()
	: fBitmapLock(),
	  fBitmap(NULL),
	  fPresentedFrames(0)
{
}


VideoTarget::~VideoTarget()
{
}


bool
VideoTarget::LockBitmap()
{
	return fBitmapLock.Lock();
}


void
VideoTarget::UnlockBitmap()
{
	fBitmapLock.Unlock();
}


void
VideoTarget::SetBitmap(const BBitmap* bitmap)
{
	LockBitmap();
	fBitmap = bitmap;
	UnlockBitmap();
}


const BBitmap*
VideoTarget::GetBitmap() const
{
	return fBitmap;
}



int64
VideoTarget::PresentedFrames() const
{
	return atomic_get64((int64*)&fPresentedFrames);
}


void
VideoTarget::FramePresented()
{
	atomic_add64(&fPresentedFrames, 1);
}

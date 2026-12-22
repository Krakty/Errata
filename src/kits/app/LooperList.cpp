/*
 * Copyright 2001-2015, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Erik Jaesler (erik@cgsoftware.com)
 */


//! Maintains a global list of all loopers in a given team.


#include "LooperList.h"

#include <Looper.h>

#include <algorithm>
#include <new>
#include <string.h>


using std::vector;

namespace BPrivate {

BLooperList gLooperList;


BLooperList::BLooperList()
{
	// fDataStorage must have the size and alignment of the vector it holds
	(void)sizeof(char[sizeof(fDataStorage) == sizeof(LooperDataList) ? 1 : -1]);
	(void)sizeof(char[__alignof__(fDataStorage) == __alignof__(LooperDataList) ? 1 : -1]);

	rw_lock_init(&fLock, "BLooperList rwlock");
	new(fDataStorage.data) LooperDataList;
}


BLooperList::~BLooperList()
{
	// exit() runs the static destructors (__cxa_finalize()) while loopers in
	// other threads may still lock and unlock (an application thread that a
	// program did not quit, such as SDL's, when it returns from main()), and
	// image fini functions that run after the static destructors may still use
	// loopers (libusb-compat calls libusb_exit()). A destroyed list made
	// IsLooperValid() read freed memory: BLooper::Lock() then failed and
	// Unlock() called the debugger with "looper must be locked before
	// proceeding". So the team's list is never torn down; the team is going
	// away anyway.
	if (this == &gLooperList)
		return;

	_Data().~LooperDataList();
	rw_lock_destroy(&fLock);
}


bool
BLooperList::Lock()
{
	return rw_lock_write_lock(&fLock) == B_OK;
}


void
BLooperList::Unlock()
{
	rw_lock_write_unlock(&fLock);
}


bool
BLooperList::IsLocked()
{
	return fLock.holder == find_thread(NULL);
}


void
BLooperList::AddLooper(BLooper* looper)
{
	WriteLocker locker(fLock);
	AssertLocked();
	if (!IsLooperValid(looper)) {
		LooperDataIterator i
			= find_if(_Data().begin(), _Data().end(), EmptySlotPred);
		if (i == _Data().end()) {
			_Data().push_back(LooperData(looper));
			looper->Lock();
		} else {
			i->looper = looper;
			looper->Lock();
		}
	}
}


bool
BLooperList::IsLooperValid(const BLooper* looper)
{
	ReadLocker locker(fLock);
	return find_if(_Data().begin(), _Data().end(),
		FindLooperPred(looper)) != _Data().end();
}


bool
BLooperList::RemoveLooper(BLooper* looper)
{
	WriteLocker locker(fLock);
	AssertLocked();

	LooperDataIterator i = find_if(_Data().begin(), _Data().end(),
		FindLooperPred(looper));
	if (i != _Data().end()) {
		i->looper = NULL;
		return true;
	}

	return false;
}


void
BLooperList::GetLooperList(BList* list)
{
	ReadLocker locker(fLock);

	for (uint32 i = 0; i < _Data().size(); ++i) {
		if (_Data()[i].looper)
			list->AddItem(_Data()[i].looper);
	}
}


int32
BLooperList::CountLoopers()
{
	ReadLocker locker(fLock);
	return (int32)_Data().size();
}


BLooper*
BLooperList::LooperAt(int32 index)
{
	ReadLocker locker(fLock);

	BLooper* looper = NULL;
	if (index < (int32)_Data().size())
		looper = _Data()[(uint32)index].looper;

	return looper;
}


BLooper*
BLooperList::LooperForThread(thread_id thread)
{
	ReadLocker locker(fLock);

	BLooper* looper = NULL;
	LooperDataIterator i
		= find_if(_Data().begin(), _Data().end(), FindThreadPred(thread));
	if (i != _Data().end())
		looper = i->looper;

	return looper;
}


BLooper*
BLooperList::LooperForName(const char* name)
{
	ReadLocker locker(fLock);

	BLooper* looper = NULL;
	LooperDataIterator i
		= find_if(_Data().begin(), _Data().end(), FindNamePred(name));
	if (i != _Data().end())
		looper = i->looper;

	return looper;
}


BLooper*
BLooperList::LooperForPort(port_id port)
{
	ReadLocker locker(fLock);

	BLooper* looper = NULL;
	LooperDataIterator i
		= find_if(_Data().begin(), _Data().end(), FindPortPred(port));
	if (i != _Data().end())
		looper = i->looper;

	return looper;
}


void
BLooperList::InitAfterFork()
{
	rw_lock_init(&fLock, "BLooperList lock");
	_Data().clear();
}


bool
BLooperList::EmptySlotPred(LooperData& data)
{
	return data.looper == NULL;
}


void
BLooperList::AssertLocked()
{
	if (!IsLocked())
		debugger("looperlist is not locked; proceed at great risk!");
}


//	#pragma mark - BLooperList::LooperData


BLooperList::LooperData::LooperData()
	:
	looper(NULL)
{
}


BLooperList::LooperData::LooperData(BLooper* looper)
	:
	looper(looper)
{
}


BLooperList::LooperData::LooperData(const LooperData& other)
{
	*this = other;
}


BLooperList::LooperData&
BLooperList::LooperData::operator=(const LooperData& other)
{
	if (this != &other)
		looper = other.looper;

	return *this;
}


bool
BLooperList::FindLooperPred::operator()(BLooperList::LooperData& data)
{
	return data.looper && looper == data.looper;
}


bool
BLooperList::FindThreadPred::operator()(LooperData& data)
{
	return data.looper && thread == data.looper->Thread();
}


bool
BLooperList::FindNamePred::operator()(LooperData& data)
{
	return data.looper && !strcmp(name, data.looper->Name());
}


bool
BLooperList::FindPortPred::operator()(LooperData& data)
{
	return data.looper && port == _get_looper_port_(data.looper);
}

}	// namespace BPrivate


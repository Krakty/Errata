/*
 * Copyright 2005, Ingo Weinhold, bonefish@users.sf.net. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef MESSAGING_SERVICE_H
#define MESSAGING_SERVICE_H


//! kernel-side implementation-private definitions for the messaging service


#include <MessagingServiceDefs.h>

#include <lock.h>


namespace BPrivate {

// MessagingArea
class MessagingArea {
public:
	~MessagingArea();

	static MessagingArea *Create(sem_id lockSem, sem_id counterSem);
	static area_id Clone(team_id team, area_id kernelAreaID, void *&address);

	static bool CheckCommandSize(int32 dataSize);

	void InitHeader();
	int32 Adopt(sem_id lockSem, sem_id counterSem);

	bool Lock();
	void Unlock();

	area_id ID() const;
	int32 Size() const;
	bool IsEmpty() const;

	void *AllocateCommand(uint32 commandWhat, int32 dataSize, bool &wasEmpty);
	void CommitCommand();

	void SetNextArea(MessagingArea *area);
	MessagingArea *NextArea() const;

private:
	MessagingArea();

	messaging_command *_CheckCommand(int32 offset, int32 &size);

	messaging_area_header	*fHeader;
	area_id					fID;
	int32					fSize;
	sem_id					fLockSem;
	sem_id					fCounterSem;
	MessagingArea			*fNextArea;
	MessagingArea			*fNextExisting;

	static mutex			sExistingLock;
	static MessagingArea	*sExisting;
};

// MessagingService
class MessagingService {
public:
	MessagingService();
	~MessagingService();

	status_t InitCheck() const;

	bool Lock();
	void Unlock();

	status_t RegisterService(sem_id lockingSem, sem_id counterSem,
		area_id &areaID);
	status_t UnregisterService();
	team_id ServerTeam() const;
	bool IsServer(team_id team) const;

	status_t SendMessage(const void *message, int32 messageSize,
		const messaging_target *targets, int32 targetCount);

private:
	bool _HasServer() const;
	int32 _AdoptAreas(sem_id lockSem, sem_id counterSem);
	status_t _AllocateCommand(int32 commandWhat, int32 size,
		MessagingArea *&area, void *&data, bool &wasEmpty);

	recursive_lock	fLock;
	team_id			fServerTeam;
	sem_id			fLockSem;
	sem_id			fCounterSem;
	MessagingArea	*fFirstArea;
	MessagingArea	*fLastArea;
	int32			fAreaCount;
	int32			fDroppedCommands;
};

}	// namespace BPrivate

using BPrivate::MessagingArea;
using BPrivate::MessagingService;

#endif	// MESSAGING_SERVICE_H

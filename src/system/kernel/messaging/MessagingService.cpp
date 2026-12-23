/*
 * Copyright 2005-2008, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */


//! kernel-side implementation of the messaging service


#include <new>
#include <string.h>

#include <AutoDeleter.h>
#include <util/AutoLock.h>
#include <BytePointer.h>
#include <KernelExport.h>
#include <KMessage.h>
#include <messaging.h>
#include <MessagingServiceDefs.h>
#include <team.h>
#include <thread.h>
#include <vfs.h>
#include <vm/vm.h>

#include "MessagingService.h"

//#define TRACE_MESSAGING_SERVICE
#ifdef TRACE_MESSAGING_SERVICE
#	define PRINT(x) dprintf x
#else
#	define PRINT(x) ;
#endif


using namespace std;

static MessagingService *sMessagingService = NULL;

static const int32 kMessagingAreaSize = B_PAGE_SIZE * 4;

// The commands that are queued while there is no server to fetch them are
// kept for the next one (the registrar is restarted when it ends), but only
// in this many areas: nobody empties them in the meantime.
static const int32 kMaxAreasWithoutServer = 256;

// A server that runs empties the areas far faster than the kernel fills
// them. One that is stopped, or hangs, does not: the areas are locked
// memory, so there is a limit for it as well, 16 MiB of commands.
static const int32 kMaxAreasWithServer = 1024;


// #pragma mark - MessagingArea


// All areas there are, whether the service has them in its list or not.
// While the lock is held, neither the service nor an area is locked:
// Clone() must not wait for those, see there.
mutex MessagingArea::sExistingLock = MUTEX_INITIALIZER("messaging areas");
MessagingArea *MessagingArea::sExisting = NULL;


MessagingArea::MessagingArea()
	:
	fID(-1),
	fNextExisting(NULL)
{
}


MessagingArea::~MessagingArea()
{
	if (fID < 0)
		return;

	mutex_lock(&sExistingLock);
	MessagingArea **link = &sExisting;
	while (*link != NULL && *link != this)
		link = &(*link)->fNextExisting;
	if (*link == this)
		*link = fNextExisting;
	mutex_unlock(&sExistingLock);

	delete_area(fID);
}


MessagingArea *
MessagingArea::Create(sem_id lockSem, sem_id counterSem)
{
	// allocate the object on the heap
	MessagingArea *area = new(nothrow) MessagingArea;
	if (!area)
		return NULL;

	// create the area
	area->fID = create_area("messaging", (void**)&area->fHeader,
		B_ANY_KERNEL_ADDRESS, kMessagingAreaSize, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		// Not B_CLONEABLE_AREA: no team but the server may map the area,
		// and that gets it from Clone().
	if (area->fID < 0) {
		delete area;
		return NULL;
	}

	// finish the initialization of the object
	area->fSize = kMessagingAreaSize;
	area->fLockSem = lockSem;
	area->fCounterSem = counterSem;
	area->fNextArea = NULL;
	area->InitHeader();

	mutex_lock(&sExistingLock);
	area->fNextExisting = sExisting;
	sExisting = area;
	mutex_unlock(&sExistingLock);

	return area;
}


/*!	Maps the messaging area with the ID \a kernelAreaID into \a team, the
	server. This is the only way the areas get into a userland team: they
	are not cloneable.

	The server calls this (through the syscall) while it holds the lock of
	the area before, and a thread that sends a message waits for that lock
	with the service locked: the service must not be locked here. The list
	of all areas has a lock of its own for that reason. It is held until the
	area is mapped, so that the area can't go meanwhile.
	\return The ID of the clone, or an error code.
*/
area_id
MessagingArea::Clone(team_id team, area_id kernelAreaID, void *&address)
{
	MutexLocker locker(sExistingLock);

	// the area must be one of ours, whatever else the kernel has
	MessagingArea *area = sExisting;
	while (area != NULL && area->fID != kernelAreaID)
		area = area->fNextExisting;
	if (area == NULL)
		return B_BAD_VALUE;

	address = NULL;
	return vm_clone_area(team, "messaging", &address, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, REGION_NO_PRIVATE_MAP, kernelAreaID,
		true);
}


void
MessagingArea::InitHeader()
{
	fHeader->lock_counter = 1;			// create locked
	fHeader->size = fSize;
	fHeader->kernel_area = fID;
	fHeader->next_kernel_area = (fNextArea ? fNextArea->ID() : -1);
	fHeader->command_count = 0;
	fHeader->first_command = 0;
	fHeader->last_command = 0;
}


/*!	Prepares the area for a new server, after the previous one has gone.
	That one may have ended at any point, also while it held the lock or
	was removing a command: the lock is reset, and the command list is
	checked and counted again. A list that can't be followed is dropped.
	The service must be locked, and no server may know the area.
	\return The number of commands in the area.
*/
int32
MessagingArea::Adopt(sem_id lockSem, sem_id counterSem)
{
	fLockSem = lockSem;
	fCounterSem = counterSem;

	// The server can write to the area: every field is read once only, and
	// checked before it is used.
	int32 count = 0;
	bool valid = true;
	int32 offset = atomic_get(&fHeader->first_command);
	if (atomic_get(&fHeader->command_count) > 0 || offset != 0) {
		// The previous server takes a command off the list by decrementing
		// the count first and setting first_command afterwards. Had it only
		// got to the first step, the first command is delivered again: it
		// had not been handled yet. That is also so when it was the only
		// command: the count is 0 then, but first_command is not, which it
		// is in an area that is really empty.
		const int32 lastOffset = atomic_get(&fHeader->last_command);
		const int32 maxCount = fSize / (int32)sizeof(messaging_command);
		while (true) {
			int32 size;
			messaging_command *command = _CheckCommand(offset, size);
			if (command == NULL || ++count > maxCount) {
				valid = false;
				break;
			}
			if (offset == lastOffset)
				break;
			offset = atomic_get(&command->next_command);
		}
	}

	if (!valid) {
		dprintf("messaging service: dropping the commands of area %" B_PRId32
			": its command list is damaged\n", fID);
		count = 0;
	}

	fHeader->lock_counter = 0;
	fHeader->size = fSize;
	fHeader->kernel_area = fID;
	fHeader->command_count = count;
	if (count == 0)
		fHeader->first_command = fHeader->last_command = 0;

	return count;
}


bool
MessagingArea::CheckCommandSize(int32 dataSize)
{
	// (compared without adding to dataSize, which may be anything)
	return dataSize >= 0
		&& dataSize <= kMessagingAreaSize
			- (int32)sizeof(messaging_area_header)
			- (int32)sizeof(messaging_command);
}


bool
MessagingArea::Lock()
{
	// benaphore-like locking
	if (atomic_add(&fHeader->lock_counter, 1) == 0)
		return true;

	return (acquire_sem(fLockSem) == B_OK);
}


void
MessagingArea::Unlock()
{
	if (atomic_add(&fHeader->lock_counter, -1) > 1)
		release_sem(fLockSem);
}


area_id
MessagingArea::ID() const
{
	return fID;
}


int32
MessagingArea::Size() const
{
	return fSize;
}


/*!	Whether the area has no command. A server that ended while it was
	taking the only command off the list has decremented the count, but
	not advanced first_command: that command has not been handled, and
	Adopt() will hand it to the next server. Until then the area is not
	empty either, or the command would be overwritten, or discarded with
	the area.
*/
bool
MessagingArea::IsEmpty() const
{
	return atomic_get(&fHeader->command_count) <= 0
		&& atomic_get(&fHeader->first_command) == 0;
}


void *
MessagingArea::AllocateCommand(uint32 commandWhat, int32 dataSize,
	bool &wasEmpty)
{
	// (checked before the size of the command is added: the sum must not
	// wrap around)
	if (dataSize < 0
		|| dataSize > fSize - (int32)sizeof(messaging_area_header)
			- (int32)sizeof(messaging_command)) {
		return NULL;
	}

	int32 size = sizeof(messaging_command) + dataSize;

	// the area is used as a ring buffer
	int32 startOffset = sizeof(messaging_area_header);

	// the simple case first: the area is empty
	int32 commandOffset;
	// The server can write to the area: every field is read once only, and
	// checked before it is used.
	// (a count of 0 with a first command is the only command of a server
	// that ended while taking it, see IsEmpty(): the new command goes
	// behind it, and Adopt() counts both)
	wasEmpty = IsEmpty();
	if (wasEmpty) {
		commandOffset = startOffset;

		// update the header
		atomic_set(&fHeader->command_count, 1);
		fHeader->first_command = fHeader->last_command = commandOffset;
	} else {
		const int32 firstCommandOffset = atomic_get(&fHeader->first_command);
		const int32 lastCommandOffset = atomic_get(&fHeader->last_command);
		int32 firstCommandSize;
		int32 lastCommandSize;
		messaging_command *firstCommand = _CheckCommand(firstCommandOffset,
			firstCommandSize);
		messaging_command *lastCommand = _CheckCommand(lastCommandOffset,
			lastCommandSize);
		if (!firstCommand || !lastCommand) {
			// something has been screwed up
			return NULL;
		}

		// find space for the command
		if (firstCommandOffset <= lastCommandOffset) {
			// not wrapped
			// try to allocate after the last command
			if (size <= fSize - (lastCommandOffset + lastCommandSize)) {
				commandOffset = (lastCommandOffset + lastCommandSize);
			} else {
				// is there enough space before the first command?
				if (size > firstCommandOffset - startOffset)
					return NULL;
				commandOffset = startOffset;
			}
		} else {
			// wrapped: we can only allocate between the last and the first
			// command
			commandOffset = lastCommandOffset + lastCommandSize;
			if (size > firstCommandOffset - commandOffset)
				return NULL;
		}

		// update the header and the last command
		atomic_add(&fHeader->command_count, 1);
		lastCommand->next_command = fHeader->last_command = commandOffset;
	}

	// init the command
	BytePointer<messaging_command> command(fHeader);
	command += commandOffset;
	command->next_command = 0;
	command->command = commandWhat;
	command->size = size;

	return command->data;
}


void
MessagingArea::CommitCommand()
{
	// TODO: If invoked while locked, we should supply B_DO_NOT_RESCHEDULE.
	release_sem(fCounterSem);
}


void
MessagingArea::SetNextArea(MessagingArea *area)
{
	fNextArea = area;
	fHeader->next_kernel_area = (fNextArea ? fNextArea->ID() : -1);
}


MessagingArea *
MessagingArea::NextArea() const
{
	return fNextArea;
}


/*!	Returns the command at \a offset, if a command can be there, and its
	(aligned) size in \a size. The offset and the size the command gives for
	itself come from memory the server can write to: both are compared with
	what is left of the area without adding to them, as a sum of two of
	them can wrap around; and the size is read exactly once, so that it
	can't change after it has been checked.
*/
messaging_command *
MessagingArea::_CheckCommand(int32 offset, int32 &size)
{
	// check offset
	if (offset < (int32)sizeof(messaging_area_header)
		|| offset > fSize - (int32)sizeof(messaging_command)
		|| (offset & 0x3)) {
		return NULL;
	}

	// get and check size
	BytePointer<messaging_command> command(fHeader);
	command += offset;
	const int32 commandSize = atomic_get(&command->size);
	if (commandSize < (int32)sizeof(messaging_command)
		|| commandSize > fSize - offset) {
		return NULL;
	}

	// align: the offset and the size of the area are aligned, so the
	// aligned size still fits
	size = (commandSize + 3) & ~0x3;

	return &command;
}


// #pragma mark - MessagingService


MessagingService::MessagingService()
	:
	fServerTeam(-1),
	fLockSem(-1),
	fCounterSem(-1),
	fFirstArea(NULL),
	fLastArea(NULL),
	fAreaCount(0),
	fDroppedCommands(0)
{
	recursive_lock_init(&fLock, "messaging service");
}


MessagingService::~MessagingService()
{
	// Should actually never be called. Once created the service stays till the
	// bitter end.
}


status_t
MessagingService::InitCheck() const
{
	return B_OK;
}


bool
MessagingService::Lock()
{
	return recursive_lock_lock(&fLock) == B_OK;
}


void
MessagingService::Unlock()
{
	recursive_lock_unlock(&fLock);
}



/*!	Returns the parent of \a team, and whether \a team runs the file at
	\a path: the kernel records the file a team was loaded from or exec()ed,
	whatever argv[0] the team was given.
*/
static team_id
team_parent_and_executable(Team* team, const char* path, bool& matches)
{
	matches = false;

	struct stat st;
	bool found = vfs_read_stat(-1, path, true, &st, true) == B_OK;

	team->LockTeamAndParent(false);
	team_id parent = team->parent != NULL ? team->parent->id : -1;
	if (found && team->executable_device == st.st_dev
		&& team->executable_node == st.st_ino) {
		matches = true;
	}
	team->UnlockTeamAndParent();

	return parent;
}


/*!	Whether the current team is the registrar that the system launch_daemon
	started: only that one may serve the kernel's messages, which include
	every node monitor and system notification. It must run the registrar
	binary of the (read-only) system package, and its parent must run the
	launch_daemon binary and be a child of the kernel.
*/
static bool
is_registrar_team()
{
	bool matches;
	team_id parentID = team_parent_and_executable(
		thread_get_current_thread()->team, "/boot/system/servers/registrar",
		matches);
	if (!matches || parentID < 0)
		return false;

	Team* parent = Team::Get(parentID);
	if (parent == NULL)
		return false;
	BReference<Team> parentReference(parent, true);

	team_id grandParentID = team_parent_and_executable(parent,
		"/boot/system/servers/launch_daemon", matches);
	return matches && grandParentID == team_get_kernel_team_id();
}


/*!	Whether the team that registered as the server still has the semaphores
	it registered with, that is, whether it still runs.
*/
bool
MessagingService::_HasServer() const
{
	if (fServerTeam < 0)
		return false;

	sem_info info;
	return get_sem_info(fCounterSem, &info) == B_OK
		&& info.team == fServerTeam;
}


/*!	Hands the areas to a new server, or takes them from the one that
	unregisters (with invalid semaphores). The commands in them stay queued;
	areas without commands are deleted, save one.
	\return The number of queued commands.
*/
int32
MessagingService::_AdoptAreas(sem_id lockSem, sem_id counterSem)
{
	int32 commandCount = 0;
	MessagingArea *area = fFirstArea;
	MessagingArea *previous = NULL;
	fFirstArea = fLastArea = NULL;
	fAreaCount = 0;

	while (area != NULL) {
		MessagingArea *next = area->NextArea();
		area->SetNextArea(NULL);

		int32 count = area->Adopt(lockSem, counterSem);
		if (count == 0 && (next != NULL || previous != NULL)) {
			delete area;
		} else {
			if (previous != NULL)
				previous->SetNextArea(area);
			else
				fFirstArea = area;
			previous = area;
			fAreaCount++;
			commandCount += count;
		}

		area = next;
	}

	fLastArea = previous;
	return commandCount;
}


status_t
MessagingService::RegisterService(sem_id lockSem, sem_id counterSem,
	area_id &areaID)
{
	// check, if a service is already registered
	if (fServerTeam >= 0) {
		// A server (the registrar) that died never unregistered: let its
		// successor take over instead of leaving the kernel without one.
		team_info teamInfo;
		if (get_team_info(fServerTeam, &teamInfo) == B_OK)
			return B_BAD_VALUE;

		dprintf("messaging service: server team %" B_PRId32 " is gone, "
			"replacing it\n", fServerTeam);
		fLockSem = -1;
		fCounterSem = -1;
		fServerTeam = -1;
	}

	status_t error = B_OK;

	// check, if the semaphores are valid and belong to the calling team
	thread_info threadInfo;
	error = get_thread_info(find_thread(NULL), &threadInfo);

	sem_info lockSemInfo;
	if (error == B_OK)
		error = get_sem_info(lockSem, &lockSemInfo);

	sem_info counterSemInfo;
	if (error == B_OK)
		error = get_sem_info(counterSem, &counterSemInfo);

	if (error != B_OK)
		return error;

	if (threadInfo.team != lockSemInfo.team
		|| threadInfo.team != counterSemInfo.team) {
		return B_BAD_VALUE;
	}

	// The commands that were queued while there was no server, and those
	// the previous server had not fetched yet, are for the new one.
	int32 commandCount = 0;
	if (fFirstArea != NULL) {
		commandCount = _AdoptAreas(lockSem, counterSem);
		if (commandCount > 0 || fDroppedCommands > 0) {
			dprintf("messaging service: %" B_PRId32 " queued commands in %"
				B_PRId32 " areas for the new server, %" B_PRId32
				" were dropped\n", commandCount, fAreaCount,
				fDroppedCommands);
		}
	} else {
		// create an area
		fFirstArea = fLastArea = MessagingArea::Create(lockSem, counterSem);
		if (!fFirstArea)
			return B_NO_MEMORY;
		fAreaCount = 1;
		fFirstArea->Unlock();
	}
	fDroppedCommands = 0;

	areaID = fFirstArea->ID();

	// store the server team and the semaphores
	fServerTeam = threadInfo.team;
	fLockSem = lockSem;
	fCounterSem = counterSem;

	// The server fetches the commands when the counter semaphore is
	// released, which is otherwise done for a command that is added to an
	// empty area. It follows the areas from the first one by itself.
	if (commandCount > 0)
		release_sem(fCounterSem);

	return B_OK;
}


status_t
MessagingService::UnregisterService()
{
	// check, if the team calling this function is indeed the server team
	thread_info threadInfo;
	status_t error = get_thread_info(find_thread(NULL), &threadInfo);
	if (error != B_OK)
		return error;

	if (fServerTeam < 0 || threadInfo.team != fServerTeam)
		return B_BAD_VALUE;

	// keep the commands that have not been fetched for the next server
	_AdoptAreas(-1, -1);

	// unset the other members
	fLockSem = -1;
	fCounterSem = -1;
	fServerTeam = -1;

	return B_OK;
}


/*!	The team that registered as the server, or -1. May be called without
	the service being locked, for a look at who it is right now.
*/
/*!	Whether \a team is the server, and still has the semaphores it
	registered with: a team that has replaced its program since has not.
	Does not need the service to be locked.
*/
bool
MessagingService::IsServer(team_id team) const
{
	return team >= 0 && team == ServerTeam() && _HasServer();
}


team_id
MessagingService::ServerTeam() const
{
	return atomic_get((int32*)&fServerTeam);
}


status_t
MessagingService::SendMessage(const void *message, int32 messageSize,
	const messaging_target *targets, int32 targetCount)
{
PRINT(("MessagingService::SendMessage(%p, %ld, %p, %ld)\n", message,
messageSize, targets, targetCount));
	if (!message || messageSize <= 0 || !targets || targetCount <= 0)
		return B_BAD_VALUE;

	// The size of the command is a sum of these: neither may be so large
	// that it would wrap around. A command must fit into an area anyway.
	if (messageSize > kMessagingAreaSize
		|| targetCount > kMessagingAreaSize / (int32)sizeof(messaging_target)) {
		return B_BAD_VALUE;
	}

	int32 dataSize = sizeof(messaging_command_send_message)
		+ targetCount * sizeof(messaging_target) + messageSize;

	// allocate space for the command
	MessagingArea *area;
	void *data;
	bool wasEmpty;
	status_t error = _AllocateCommand(MESSAGING_COMMAND_SEND_MESSAGE, dataSize,
		area, data, wasEmpty);
	if (error != B_OK) {
		PRINT(("MessagingService::SendMessage(): Failed to allocate space for "
			"send message command.\n"));
		return error;
	}
PRINT(("  Allocated space for send message command: area: %p, data: %p, "
"wasEmpty: %d\n", area, data, wasEmpty));

	// prepare the command
	messaging_command_send_message *command
		= (messaging_command_send_message*)data;
	command->message_size = messageSize;
	command->target_count = targetCount;
	memcpy(command->targets, targets, sizeof(messaging_target) * targetCount);
	memcpy((char*)command + (dataSize - messageSize), message, messageSize);

	// shoot
	area->Unlock();
	if (wasEmpty)
		area->CommitCommand();

	return B_OK;
}


status_t
MessagingService::_AllocateCommand(int32 commandWhat, int32 size,
	MessagingArea *&area, void *&data, bool &wasEmpty)
{
	if (!MessagingArea::CheckCommandSize(size))
		return B_BAD_VALUE;

	if (!fFirstArea) {
		// There has not been a server yet: queue the command for it.
		fFirstArea = fLastArea = MessagingArea::Create(fLockSem, fCounterSem);
		if (!fFirstArea)
			return B_NO_MEMORY;
		fAreaCount = 1;
		fFirstArea->Unlock();
	}

	// delete the discarded areas (save one)
	ObjectDeleter<MessagingArea> discardedAreaDeleter;
	MessagingArea *discardedArea = NULL;

	while (fFirstArea != fLastArea) {
		area = fFirstArea;
		area->Lock();
		if (!area->IsEmpty()) {
			area->Unlock();
			break;
		}

		PRINT(("MessagingService::_AllocateCommand(): Discarding area: %p\n",
			area));

		fFirstArea = area->NextArea();
		area->SetNextArea(NULL);
		discardedArea = area;
		discardedAreaDeleter.SetTo(area);
		fAreaCount--;
	}

	// allocate space for the command in the last area
	area = fLastArea;
	area->Lock();
	data = area->AllocateCommand(commandWhat, size, wasEmpty);

	if (!data) {
		// not enough space in the last area: create a new area or reuse a
		// discarded one
		if (discardedArea) {
			area = discardedAreaDeleter.Detach();
			area->InitHeader();
			PRINT(("MessagingService::_AllocateCommand(): Not enough space "
				"left in current area. Recycling discarded one: %p\n", area));
		} else if (fAreaCount >= kMaxAreasWithoutServer
			&& (fAreaCount >= kMaxAreasWithServer || !_HasServer())) {
			// Nobody fetches the commands: don't queue without limit.
			if ((fDroppedCommands++ % 100000) == 0) {
				dprintf("messaging service: %s, and %" B_PRId32 " areas of "
					"commands are queued: dropping further commands\n",
					_HasServer() ? "the server does not fetch them"
						: "no server", fAreaCount);
			}
			fLastArea->Unlock();
			return B_NO_MEMORY;
		} else {
			area = MessagingArea::Create(fLockSem, fCounterSem);
			PRINT(("MessagingService::_AllocateCommand(): Not enough space "
				"left in current area. Allocated new one: %p\n", area));
		}
		if (!area) {
			fLastArea->Unlock();
			return B_NO_MEMORY;
		}

		// add the new area
		fLastArea->SetNextArea(area);
		fLastArea->Unlock();
		fLastArea = area;
		fAreaCount++;

		// allocate space for the command
		data = area->AllocateCommand(commandWhat, size, wasEmpty);

		if (!data) {
			// that should never happen
			area->Unlock();
			return B_NO_MEMORY;
		}
	}

	return B_OK;
}


// #pragma mark - kernel private


status_t
send_message(const void *message, int32 messageSize,
	const messaging_target *targets, int32 targetCount)
{
	// check, if init_messaging_service() has been called yet
	if (!sMessagingService)
		return B_NO_INIT;

	if (!sMessagingService->Lock())
		return B_BAD_VALUE;

	status_t error = sMessagingService->SendMessage(message, messageSize,
		targets, targetCount);

	sMessagingService->Unlock();

	return error;
}


status_t
send_message(const KMessage *message, const messaging_target *targets,
	int32 targetCount)
{
	if (!message)
		return B_BAD_VALUE;

	return send_message(message->Buffer(), message->ContentSize(), targets,
		targetCount);
}


status_t
init_messaging_service()
{
	static char buffer[sizeof(MessagingService)];

	if (!sMessagingService)
		sMessagingService = new(buffer) MessagingService;

	status_t error = sMessagingService->InitCheck();

	// cleanup on error
	if (error != B_OK) {
		dprintf("ERROR: Failed to init messaging service: %s\n",
			strerror(error));
		sMessagingService->~MessagingService();
		sMessagingService = NULL;
	}

	return error;
}


// #pragma mark - syscalls


/** \brief Called by the userland server to register itself as a messaging
		   service for the kernel.
	\param lockingSem A semaphore used for locking the shared data. Semaphore
		   counter must be initialized to 0.
	\param counterSem A semaphore released every time the kernel pushes a
		   command into an empty area. Semaphore counter must be initialized
		   to 0.
	\return
	- The ID of the kernel area used for communication, if everything went fine,
	- an error code otherwise.
*/
area_id
_user_register_messaging_service(sem_id lockSem, sem_id counterSem)
{
	// check, if init_messaging_service() has been called yet
	if (!sMessagingService)
		return B_NO_INIT;

	// checked before locking the service: it takes team locks
	if (!is_registrar_team())
		return B_NOT_ALLOWED;

	if (!sMessagingService->Lock())
		return B_BAD_VALUE;

	area_id areaID = 0;
	status_t error = sMessagingService->RegisterService(lockSem, counterSem,
		areaID);

	sMessagingService->Unlock();

	return (error != B_OK ? error : areaID);
}


/** \brief Called by the userland server to map one of the areas of the
		   messaging service: the one _user_register_messaging_service()
		   returned, or one that the header of an area it has names as the
		   next one. Nobody else gets them.
	\param kernelArea The ID of the kernel's area.
	\param userAddress Where the address of the clone is returned.
	\return The ID of the clone in the server team, or an error code.
*/
area_id
_user_clone_messaging_area(area_id kernelArea, void **userAddress)
{
	// check, if init_messaging_service() has been called yet
	if (!sMessagingService)
		return B_NO_INIT;

	if (!IS_USER_ADDRESS(userAddress))
		return B_BAD_ADDRESS;

	// The caller must be the team that is registered as the server, which
	// only the registrar can be, see _user_register_messaging_service().
	// The service is not locked for this, and nothing else is done that
	// could wait for a thread that sends a message (is_registrar_team()
	// looks at files), see MessagingArea::Clone(). A team that registers or
	// unregisters at this very moment is its own problem.
	// The team must still be the program that registered: exec() keeps the
	// ID of the team, but ends the server, whose semaphores go with it.
	const team_id team = team_get_current_team_id();
	if (!sMessagingService->IsServer(team))
		return B_NOT_ALLOWED;

	void *address = NULL;
	area_id clonedArea = MessagingArea::Clone(team, kernelArea, address);
	if (clonedArea < 0)
		return clonedArea;

	if (user_memcpy(userAddress, &address, sizeof(address)) != B_OK) {
		vm_delete_area(team, clonedArea, true);
		return B_BAD_ADDRESS;
	}

	return clonedArea;
}


status_t
_user_unregister_messaging_service()
{
	// check, if init_messaging_service() has been called yet
	if (!sMessagingService)
		return B_NO_INIT;

	if (!sMessagingService->Lock())
		return B_BAD_VALUE;

	status_t error = sMessagingService->UnregisterService();

	sMessagingService->Unlock();

	return error;
}

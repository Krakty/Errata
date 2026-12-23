/*
 * Copyright 2001-2019, Axel Dörfler, axeld@pinc-software.de.
 * This file may be used under the terms of the MIT License.
 */


//! superblock, mounting, etc.


#include "Attribute.h"
#include "CheckVisitor.h"
#include "Debug.h"
#include "file_systems/DeviceOpener.h"
#include "Inode.h"
#include "Journal.h"
#include "Query.h"
#include "Volume.h"

#ifdef BFS_FREEZE_SUPPORT
#	include <syscalls.h>
#	include <vfs.h>
#endif


static const int32 kDesiredAllocationGroups = 56;
	// This is the number of allocation groups that will be tried
	// to be given for newly initialized disks.
	// That's only relevant for smaller disks, though, since any
	// of today's disk sizes already reach the maximum length
	// of an allocation group (65536 blocks).
	// It seems to create appropriate numbers for smaller disks
	// with this setting, though (i.e. you can create a 400 MB
	// file on a 1 GB disk without the need for double indirect
	// blocks).


//	#pragma mark -


bool
disk_super_block::IsMagicValid() const
{
	return Magic1() == (int32)SUPER_BLOCK_MAGIC1
		&& Magic2() == (int32)SUPER_BLOCK_MAGIC2
		&& Magic3() == (int32)SUPER_BLOCK_MAGIC3;
}


bool
disk_super_block::IsValid() const
{
	if (!IsMagicValid()
		|| (int32)block_size != inode_size
		|| ByteOrder() != SUPER_BLOCK_FS_LENDIAN
		|| (1UL << BlockShift()) != BlockSize()
		|| AllocationGroups() < 1
		|| AllocationGroupShift() < 1
		|| BlocksPerAllocationGroup() < 1
		|| NumBlocks() < 10
		|| AllocationGroups() != divide_roundup(NumBlocks(),
			1L << AllocationGroupShift()))
		return false;

	return true;
}


void
disk_super_block::Initialize(const char* diskName, off_t numBlocks,
	uint32 blockSize)
{
	memset(this, 0, sizeof(disk_super_block));

	magic1 = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_MAGIC1);
	magic2 = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_MAGIC2);
	magic3 = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_MAGIC3);
	fs_byte_order = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_FS_LENDIAN);
	flags = HOST_ENDIAN_TO_BFS_INT32(SUPER_BLOCK_DISK_CLEAN);

	strlcpy(name, diskName, sizeof(name));

	int32 blockShift = 9;
	while ((1UL << blockShift) < blockSize) {
		blockShift++;
	}

	block_size = inode_size = HOST_ENDIAN_TO_BFS_INT32(blockSize);
	block_shift = HOST_ENDIAN_TO_BFS_INT32(blockShift);

	num_blocks = HOST_ENDIAN_TO_BFS_INT64(numBlocks);
	used_blocks = 0;

	// Get the minimum ag_shift (that's determined by the block size)

	int32 bitsPerBlock = blockSize << 3;
	off_t bitmapBlocks = (numBlocks + bitsPerBlock - 1) / bitsPerBlock;
	int32 bitmapBlocksPerGroup = 1;
	int32 groupShift = 13;

	for (int32 i = 8192; i < bitsPerBlock; i *= 2) {
		groupShift++;
	}

	// Many allocation groups help applying allocation policies, but if
	// they are too small, we will need to many block_runs to cover large
	// files (see above to get an explanation of the kDesiredAllocationGroups
	// constant).

	int32 numGroups;

	while (true) {
		numGroups = (bitmapBlocks + bitmapBlocksPerGroup - 1) / bitmapBlocksPerGroup;
		if (numGroups > kDesiredAllocationGroups) {
			if (groupShift == 16)
				break;

			groupShift++;
			bitmapBlocksPerGroup *= 2;
		} else
			break;
	}

	num_ags = HOST_ENDIAN_TO_BFS_INT32(numGroups);
	// blocks_per_ag holds the number of bitmap blocks that are in each allocation group
	blocks_per_ag = HOST_ENDIAN_TO_BFS_INT32(bitmapBlocksPerGroup);
	ag_shift = HOST_ENDIAN_TO_BFS_INT32(groupShift);
}


//	#pragma mark -


Volume::Volume(fs_volume* volume)
	:
	fVolume(volume),
	fBlockAllocator(this),
	fRootNode(NULL),
	fIndicesNode(NULL),
	fDirtyCachedBlocks(0),
	fFlags(0),
	fDebuggerOnCorruption(false),
	fCheckingThread(-1),
	fCheckVisitor(NULL),
	fGrowing(false)
{
	mutex_init(&fLock, "bfs volume");
	mutex_init(&fQueryLock, "bfs queries");
#ifdef BFS_FREEZE_SUPPORT
	mutex_init(&fFreezeLock, "bfs freeze");
	fFreezeCondition.Init(this, "bfs frozen");
	fFrozen = false;
	fJournalFrozen = false;
	fActiveWriters = 0;
	fFreezer = -1;
	fFrozenSem = -1;
	fThawSem = -1;
	fFreezeStatus = B_OK;
	fFreezeTimeout = 0;
#endif
}


Volume::~Volume()
{
#ifdef BFS_FREEZE_SUPPORT
	mutex_destroy(&fFreezeLock);
#endif
	mutex_destroy(&fQueryLock);
	mutex_destroy(&fLock);
}


bool
Volume::IsValidSuperBlock() const
{
	return fSuperBlock.IsValid();
}


/*!	Checks whether the given block number may be the location of an inode block.
*/
bool
Volume::IsValidInodeBlock(off_t block) const
{
	return block > fSuperBlock.LogEnd() && block < NumBlocks();
}


/*!	Called when the file system finds its on-disk structures corrupt:
	logs what was found where, and switches the volume to read-only, so
	that the damage does not spread. The caller fails the operation (with
	B_BAD_DATA); corrupt media must not take the system down. Only with
	"debugger_on_corruption true" in the "bfs" driver settings does it
	enter the kernel debugger, to look at the state that led to it.
*/
void
Volume::Panic(const char* what, ino_t inode, off_t block, const char* caller)
{
	FATAL(("volume \"%s\" is corrupt: %s (inode %" B_PRIdINO
		", block %" B_PRIdOFF ", in %s)%s\n", Name(),
		what != NULL ? what : "inconsistent data", inode, block,
		caller != NULL ? caller : "?",
		IsReadOnly() ? "" : "; it is read-only now, run checkfs on it"));
	fFlags |= VOLUME_READ_ONLY;

	if (fDebuggerOnCorruption)
		kernel_debugger("BFS panics!");
}


status_t
Volume::Mount(const char* deviceName, uint32 flags)
{
	// TODO: validate the FS in write mode as well!
#if (B_HOST_IS_LENDIAN && defined(BFS_BIG_ENDIAN_ONLY)) \
	|| (B_HOST_IS_BENDIAN && defined(BFS_LITTLE_ENDIAN_ONLY))
	// in big endian mode, we only mount read-only for now
	flags |= B_MOUNT_READ_ONLY;
#endif

#if !defined(FS_SHELL) && !defined(_BOOT_MODE)
	void* settings = load_driver_settings("bfs");
	if (settings != NULL) {
		fDebuggerOnCorruption = get_driver_boolean_parameter(settings,
			"debugger_on_corruption", false, true);
		unload_driver_settings(settings);
	}
#endif

	DeviceOpener opener(deviceName, (flags & B_MOUNT_READ_ONLY) != 0
		? O_RDONLY : O_RDWR);
	fDevice = opener.Device();
	if (fDevice < B_OK)
		RETURN_ERROR(fDevice);

	if (opener.IsReadOnly())
		fFlags |= VOLUME_READ_ONLY;

	// read the superblock
	if (Identify(fDevice, &fSuperBlock) != B_OK) {
		FATAL(("invalid superblock!\n"));
		return B_BAD_VALUE;
	}

	// initialize short hands to the superblock (to save byte swapping)
	fBlockSize = fSuperBlock.BlockSize();
	fBlockShift = fSuperBlock.BlockShift();
	fAllocationGroupShift = fSuperBlock.AllocationGroupShift();

	// check if the device size is large enough to hold the file system
	off_t diskSize;
	if (opener.GetSize(&diskSize, &fDeviceBlockSize) != B_OK)
		RETURN_ERROR(B_ERROR);
	if (diskSize < (NumBlocks() << BlockShift())) {
		FATAL(("Disk size (%" B_PRIdOFF " bytes) < file system size (%"
			B_PRIdOFF " bytes)!\n", diskSize, NumBlocks() << BlockShift()));
		RETURN_ERROR(B_BAD_VALUE);
	}

	// set the current log pointers, so that journaling will work correctly
	fLogStart = fSuperBlock.LogStart();
	fLogEnd = fSuperBlock.LogEnd();

	if ((fBlockCache = opener.InitCache(NumBlocks(), fBlockSize)) == NULL)
		return B_ERROR;

	fJournal = new(std::nothrow) Journal(this);
	if (fJournal == NULL)
		return B_NO_MEMORY;

	status_t status = fJournal->InitCheck();
	if (status < B_OK) {
		FATAL(("could not initialize journal: %s!\n", strerror(status)));
		return status;
	}

	// replaying the log is the first thing we will do on this disk
	status = fJournal->ReplayLog();
	if (status != B_OK) {
		FATAL(("Replaying log failed, data may be corrupted, volume "
			"read-only.\n"));
		fFlags |= VOLUME_READ_ONLY;
			// TODO: if this is the boot volume, Bootscript will assume this
			// is a CD...
			// TODO: it would be nice to have a user visible alert instead
			// of letting him just find this in the syslog.
	}

	status = fBlockAllocator.Initialize();
	if (status != B_OK) {
		FATAL(("could not initialize block bitmap allocator!\n"));
		return status;
	}

	fRootNode = new(std::nothrow) Inode(this, ToVnode(Root()));
	if (fRootNode != NULL && fRootNode->InitCheck() == B_OK) {
		status = publish_vnode(fVolume, ToVnode(Root()), (void*)fRootNode,
			&gBFSVnodeOps, fRootNode->Mode(), 0);
		if (status == B_OK) {
			// try to get indices root dir

			if (!Indices().IsZero()) {
				fIndicesNode = new(std::nothrow) Inode(this,
					ToVnode(Indices()));
			}

			if (fIndicesNode == NULL
				|| fIndicesNode->InitCheck() < B_OK
				|| !fIndicesNode->IsContainer()) {
				INFORM(("bfs: volume doesn't have indices!\n"));

				if (fIndicesNode) {
					// if this is the case, the index root node is gone bad,
					// and BFS switch to read-only mode
					fFlags |= VOLUME_READ_ONLY;
					delete fIndicesNode;
					fIndicesNode = NULL;
				}
			} else {
				// we don't use the vnode layer to access the indices node
			}
		} else {
			FATAL(("could not create root node: publish_vnode() failed!\n"));
			delete fRootNode;
			return status;
		}
	} else {
		status = B_BAD_VALUE;
		FATAL(("could not create root node!\n"));

		// We need to wait for the block allocator to finish
		fBlockAllocator.Uninitialize();
		return status;
	}

	// all went fine
	opener.Keep();
	return B_OK;
}


status_t
Volume::Unmount()
{
#ifdef BFS_FREEZE_SUPPORT
	Thaw();
#endif
	put_vnode(fVolume, ToVnode(Root()));

	fBlockAllocator.Uninitialize();

	// This will also flush the log & all blocks to disk
	delete fJournal;
	fJournal = NULL;

	delete fIndicesNode;

	block_cache_delete(fBlockCache, !IsReadOnly());
	close(fDevice);

	return B_OK;
}


status_t
Volume::Sync()
{
#ifdef BFS_FREEZE_SUPPORT
	// A frozen volume has been written back already, and its journal stays
	// locked until it thaws.
	if (fJournalFrozen)
		return B_OK;
#endif
	return fJournal->FlushLogAndBlocks();
}


#ifdef BFS_FREEZE_SUPPORT


/*!	Freezes the volume, so that a snapshot of its device is consistent and
	needs no journal replay: no new writes begin, the ones under way finish,
	the file caches, the log and the block cache are written back, and the
	journal stays locked, so no transaction starts until Thaw(), or until
	 timeout passes, whichever comes first. Reads go on as usual.
*/
status_t
Volume::Freeze(bigtime_t timeout)
{
	if (IsReadOnly())
		return B_READ_ONLY_DEVICE;
	if (timeout <= 0)
		return B_BAD_VALUE;

	MutexLocker locker(fFreezeLock);
	if (fFrozen)
		return B_BUSY;

	// A check holds the journal until it is done, which the freeze would
	// have to wait for with writes already held back: a check that writes
	// to this volume (its output, say) would then never end. And a volume
	// that is being grown is busy as well.
	if (fCheckVisitor != NULL || fGrowing)
		return B_BUSY;

	// a freezer that thawed by its timeout is still to be waited for
	_CollectFreezer();

	fFrozen = true;

	// let the writes under way finish
	while (fActiveWriters > 0) {
		ConditionVariableEntry entry;
		fFreezeCondition.Add(&entry);
		locker.Unlock();
		entry.Wait();
		locker.Lock();
	}
	locker.Unlock();

	// Writes through shared mappings of our files wait from now on, and the
	// pages they changed are marked modified.
	status_t status = vfs_freeze_mapped_files(ID(), true);
	if (status != B_OK) {
		locker.Lock();
		fFrozen = false;
		fFreezeCondition.NotifyAll();
		return status;
	}

	// Write back the file caches; Sync() of a frozen volume does nothing,
	// and this one's journal is not locked yet.
	_kern_sync();

	status = fFrozenSem = create_sem(0, "bfs frozen");
	if (status >= B_OK)
		status = fThawSem = create_sem(0, "bfs thaw");
	if (status >= B_OK) {
		fFreezeTimeout = timeout;
		fFreezeStatus = B_ERROR;
		status = fFreezer = spawn_kernel_thread(&_FreezerEntry, "bfs freezer",
			B_NORMAL_PRIORITY, this);
	}
	if (status >= B_OK)
		status = resume_thread(fFreezer);
	if (status >= B_OK) {
		// the freezer has the journal locked, or has given up
		while ((status = acquire_sem(fFrozenSem)) == B_INTERRUPTED)
			;
		if (status == B_OK)
			status = fFreezeStatus;
	}

	if (status != B_OK) {
		locker.Lock();
		if (fFreezer >= 0 && fFreezeStatus == B_OK) {
			// cannot happen without an acquire_sem() failure: let go
			release_sem(fThawSem);
		}
		_CollectFreezer();
		vfs_freeze_mapped_files(ID(), false);
		fFrozen = false;
		fFreezeCondition.NotifyAll();
		return status;
	}

	dprintf("bfs: froze volume \"%s\" for up to %" B_PRId64 " s\n", Name(),
		timeout / 1000000);
	return B_OK;
}


/*!	Thaws a frozen volume. Returns \c B_TIMED_OUT if it had thawed already,
	because its freeze timed out, and \c B_BAD_VALUE if it was not frozen.
*/
status_t
Volume::Thaw()
{
	MutexLocker locker(fFreezeLock);
	if (fFreezer < 0)
		return B_BAD_VALUE;

	bool timedOut = !fFrozen;
	if (!timedOut)
		release_sem(fThawSem);
	_CollectFreezer();

	return timedOut ? B_TIMED_OUT : B_OK;
}


bool
Volume::IsFrozen()
{
	MutexLocker locker(fFreezeLock);
	return fFrozen;
}


/*!	Called by bfs_write() before it writes: waits while the volume is
	frozen.
*/
void
Volume::EnterWrite()
{
	MutexLocker locker(fFreezeLock);
	while (fFrozen) {
		ConditionVariableEntry entry;
		fFreezeCondition.Add(&entry);
		locker.Unlock();
		entry.Wait();
		locker.Lock();
	}
	fActiveWriters++;
}


void
Volume::ExitWrite()
{
	MutexLocker locker(fFreezeLock);
	if (--fActiveWriters == 0 && fFrozen)
		fFreezeCondition.NotifyAll();
}


/*static*/ status_t
Volume::_FreezerEntry(void* data)
{
	return ((Volume*)data)->_Freezer();
}


/*!	The freezer thread owns the journal lock while the volume is frozen: the
	lock belongs to a thread, and no thread of the caller can hold it from
	one ioctl() to the next.
*/
status_t
Volume::_Freezer()
{
	// Waits for the transactions under way, writes the log, and writes back
	// the block cache, so that the log is empty and the super block clean.
	// Writing back the block cache does not make the log empty at once: the
	// block cache tells the journal that an entry's blocks are home from
	// another thread, and only then does the journal move the log start
	// and write the super block. Wait for that as well, or the device may
	// still hold a log to replay when the freeze is reported, and the
	// super block is written while the volume is frozen.
	status_t status;
	for (int32 tries = 0;; tries++) {
		status = fJournal->FlushLogAndLockJournal();
		if (status != B_OK || fJournal->IsEmpty())
			break;

		fJournal->Unlock(NULL, true);
		if (tries == 200) {
			status = B_BUSY;
			break;
		}
		snooze(50000);
	}
	if (status == B_OK) {
		fJournalFrozen = true;
		ioctl(fDevice, B_FLUSH_DRIVE_CACHE);
	}

	fFreezeStatus = status;
	release_sem(fFrozenSem);
	if (status != B_OK)
		return status;

	status = acquire_sem_etc(fThawSem, 1, B_RELATIVE_TIMEOUT, fFreezeTimeout);
	while (status == B_INTERRUPTED) {
		status = acquire_sem_etc(fThawSem, 1, B_RELATIVE_TIMEOUT,
			fFreezeTimeout);
	}
	if (status == B_TIMED_OUT) {
		dprintf("bfs: volume \"%s\" thaws, its freeze timed out\n", Name());
	}

	fJournalFrozen = false;
	fJournal->Unlock(NULL, true);
	vfs_freeze_mapped_files(ID(), false);

	MutexLocker locker(fFreezeLock);
	fFrozen = false;
	fFreezeCondition.NotifyAll();
	dprintf("bfs: thawed volume \"%s\"\n", Name());
	return B_OK;
}


//!	Waits for the freezer thread to end. fFreezeLock must be held.
void
Volume::_CollectFreezer()
{
	if (fFreezer >= 0) {
		status_t result;
		thread_id freezer = fFreezer;
		fFreezer = -1;
		mutex_unlock(&fFreezeLock);
		wait_for_thread(freezer, &result);
		mutex_lock(&fFreezeLock);
	}
	if (fFrozenSem >= 0) {
		delete_sem(fFrozenSem);
		fFrozenSem = -1;
	}
	if (fThawSem >= 0) {
		delete_sem(fThawSem);
		fThawSem = -1;
	}
}


#endif	// BFS_FREEZE_SUPPORT


status_t
Volume::ValidateBlockRun(block_run run)
{
	if (run.AllocationGroup() < 0
		|| run.AllocationGroup() >= (int32)AllocationGroups()
		|| run.Start() > (1UL << AllocationGroupShift())
		|| run.length == 0
		|| uint32(run.Length() + run.Start())
				> (1UL << AllocationGroupShift())
		|| !IsValidBlockRange(ToBlock(run), run.Length())) {
		char what[80];
		snprintf(what, sizeof(what), "invalid block run (%d, %d, %d)",
			(int)run.AllocationGroup(), run.Start(), run.Length());
		Panic(what, -1, -1, "ValidateBlockRun");
		return B_BAD_DATA;
	}
	return B_OK;
}


block_run
Volume::ToBlockRun(off_t block) const
{
	block_run run;
	run.allocation_group = HOST_ENDIAN_TO_BFS_INT32(
		block >> AllocationGroupShift());
	run.start = HOST_ENDIAN_TO_BFS_INT16(
		block & ((1LL << AllocationGroupShift()) - 1));
	run.length = HOST_ENDIAN_TO_BFS_INT16(1);
	return run;
}


status_t
Volume::CreateIndicesRoot(Transaction& transaction)
{
	off_t id;
	status_t status = Inode::Create(transaction, NULL, NULL,
		S_INDEX_DIR | S_STR_INDEX | S_DIRECTORY | 0700, 0, 0, NULL, &id,
		&fIndicesNode, NULL, BFS_DO_NOT_PUBLISH_VNODE);
	if (status < B_OK)
		RETURN_ERROR(status);

	fSuperBlock.indices = ToBlockRun(id);
	return WriteSuperBlock();
}


status_t
Volume::CreateVolumeID(Transaction& transaction)
{
	Attribute attr(fRootNode);
	status_t status;
	attr_cookie* cookie;
	status = attr.Create("be:volume_id", B_UINT64_TYPE, O_RDWR, &cookie);
	if (status == B_OK) {
		static bool seeded = false;
		if (!seeded) {
			// seed the random number generator for the be:volume_id attribute.
			srand(time(NULL));
			seeded = true;
		}
		uint64_t id;
		size_t length = sizeof(id);
		id = ((uint64_t)rand() << 32) | rand();
		attr.Write(transaction, cookie, 0, (uint8_t *)&id, &length, NULL);
	}
	return status;
}



status_t
Volume::AllocateForInode(Transaction& transaction, const Inode* parent,
	mode_t type, block_run& run)
{
	return fBlockAllocator.AllocateForInode(transaction, &parent->BlockRun(),
		type, run);
}


status_t
Volume::WriteSuperBlock()
{
	if (write_pos(fDevice, 512, &fSuperBlock, sizeof(disk_super_block))
			!= sizeof(disk_super_block))
		return B_IO_ERROR;

	return B_OK;
}


InodeList&
Volume::RemovedInodes()
{
	// This list is guarded by the transaction lock.
	fJournal->AssertLocked();
	return fRemovedInodes;
}


void
Volume::UpdateLiveQueries(Inode* inode, const char* attribute, int32 type,
	const uint8* oldKey, size_t oldLength, const uint8* newKey,
	size_t newLength)
{
	MutexLocker _(fQueryLock);

	DoublyLinkedList<Query>::Iterator iterator = fQueries.GetIterator();
	while (iterator.HasNext()) {
		Query* query = iterator.Next();
		query->LiveUpdate(inode, attribute, type, oldKey, oldLength, newKey,
			newLength);
	}
}


void
Volume::UpdateLiveQueriesRenameMove(Inode* inode, ino_t oldDirectoryID,
	const char* oldName, ino_t newDirectoryID, const char* newName)
{
	MutexLocker _(fQueryLock);

	size_t oldLength = strlen(oldName);
	size_t newLength = strlen(newName);

	DoublyLinkedList<Query>::Iterator iterator = fQueries.GetIterator();
	while (iterator.HasNext()) {
		Query* query = iterator.Next();
		query->LiveUpdateRenameMove(inode, oldDirectoryID, oldName, oldLength,
			newDirectoryID, newName, newLength);
	}
}


/*!	Checks if there is a live query whose results depend on the presence
	or value of the specified attribute.
	Don't use it if you already have all the data together to evaluate
	the queries - it wouldn't safe you anything in this case.
*/
bool
Volume::CheckForLiveQuery(const char* attribute)
{
	MutexLocker _(fQueryLock);
	// TODO: check for a live query that depends on the specified attribute
	return !fQueries.IsEmpty();
}


void
Volume::AddQuery(Query* query)
{
	MutexLocker _(fQueryLock);
	fQueries.Add(query);
}


void
Volume::RemoveQuery(Query* query)
{
	MutexLocker _(fQueryLock);
	fQueries.Remove(query);
}


status_t
Volume::CreateCheckVisitor()
{
	// A check does not start while the volume is frozen, or about to be
	// (see Freeze()), or while it is grown (see Grow()). Freeze() and Grow()
	// look at fCheckVisitor with the lock they hold of these two.
	MutexLocker locker(fLock);
#ifdef BFS_FREEZE_SUPPORT
	MutexLocker freezeLocker(fFreezeLock);
	if (fFrozen)
		return B_BUSY;
#endif

	if (fCheckVisitor != NULL || fGrowing)
		return B_BUSY;

	fCheckVisitor = new(std::nothrow) ::CheckVisitor(this);
	if (fCheckVisitor == NULL)
		return B_NO_MEMORY;

	return B_OK;
}


void
Volume::DeleteCheckVisitor()
{
	// The allocator tells the visitor about the blocks it changes, with its
	// lock held (BlockAllocator::_BlocksChanged()): take the visitor away
	// under that lock, or a thread that allocates or frees blocks while the
	// check ends uses it after it was deleted.
	::CheckVisitor* visitor;
	{
		RecursiveLocker locker(Allocator().Lock());
		visitor = fCheckVisitor;
		fCheckVisitor = NULL;
	}
	delete visitor;
}


//	#pragma mark - Disk scanning and initialization


/*static*/ status_t
Volume::CheckSuperBlock(const uint8* data, uint32* _offset)
{
	disk_super_block* superBlock = (disk_super_block*)(data + 512);
	if (superBlock->IsMagicValid()) {
		if (superBlock->IsValid()) {
			if (_offset != NULL)
				*_offset = 512;
			return B_OK;
		}

		FATAL(("invalid superblock at offset 512!\n"));
	}

#ifndef BFS_LITTLE_ENDIAN_ONLY
	// For PPC, the superblock might be located at offset 0
	superBlock = (disk_super_block*)data;
	if (superBlock->IsValid()) {
		if (_offset != NULL)
			*_offset = 0;
		return B_OK;
	}
#endif

	return B_BAD_VALUE;
}


/*static*/ status_t
Volume::Identify(int fd, disk_super_block* superBlock)
{
	uint8 buffer[1024];
	if (read_pos(fd, 0, buffer, sizeof(buffer)) != sizeof(buffer))
		return B_IO_ERROR;

	uint32 offset;
	if (CheckSuperBlock(buffer, &offset) != B_OK)
		return B_BAD_VALUE;

	memcpy(superBlock, buffer + offset, sizeof(disk_super_block));
	return B_OK;
}


status_t
Volume::Initialize(int fd, const char* name, uint32 blockSize,
	uint32 flags)
{
	// although there is no really good reason for it, we won't
	// accept '/' in disk names (mkbfs does this, too - and since
	// Tracker names mounted volumes like their name)
	if (strchr(name, '/') != NULL)
		return B_BAD_VALUE;

	if (blockSize != 1024 && blockSize != 2048 && blockSize != 4096
		&& blockSize != 8192)
		return B_BAD_VALUE;

	DeviceOpener opener(fd, O_RDWR);
	if (opener.Device() < B_OK)
		return B_BAD_VALUE;

	if (opener.IsReadOnly())
		return B_READ_ONLY_DEVICE;

	fDevice = opener.Device();

	uint32 deviceBlockSize;
	off_t deviceSize;
	if (opener.GetSize(&deviceSize, &deviceBlockSize) < B_OK)
		return B_ERROR;

	off_t numBlocks = deviceSize / blockSize;

	// create valid superblock

	fSuperBlock.Initialize(name, numBlocks, blockSize);

	// initialize short hands to the superblock (to save byte swapping)
	fBlockSize = fSuperBlock.BlockSize();
	fBlockShift = fSuperBlock.BlockShift();
	fAllocationGroupShift = fSuperBlock.AllocationGroupShift();

	// determine log size depending on the size of the volume
	off_t logSize = 2048;
	if (numBlocks <= 20480)
		logSize = 512;
	if (deviceSize > 1LL * 1024 * 1024 * 1024)
		logSize = 4096;

	// since the allocator has not been initialized yet, we
	// cannot use BlockAllocator::BitmapSize() here
	off_t bitmapBlocks = (numBlocks + blockSize * 8 - 1) / (blockSize * 8);

	fSuperBlock.log_blocks = ToBlockRun(bitmapBlocks + 1);
	fSuperBlock.log_blocks.length = HOST_ENDIAN_TO_BFS_INT16(logSize);
	fSuperBlock.log_start = fSuperBlock.log_end = HOST_ENDIAN_TO_BFS_INT64(
		ToBlock(Log()));

	// set the current log pointers, so that journaling will work correctly
	fLogStart = fSuperBlock.LogStart();
	fLogEnd = fSuperBlock.LogEnd();

	if (!IsValidSuperBlock())
		RETURN_ERROR(B_ERROR);

	if ((fBlockCache = opener.InitCache(NumBlocks(), fBlockSize)) == NULL)
		return B_ERROR;

	fJournal = new(std::nothrow) Journal(this);
	if (fJournal == NULL || fJournal->InitCheck() < B_OK)
		RETURN_ERROR(B_ERROR);

	// ready to write data to disk

	Transaction transaction(this, 0);

	if (fBlockAllocator.InitializeAndClearBitmap(transaction) < B_OK)
		RETURN_ERROR(B_ERROR);

	off_t id;
	status_t status = Inode::Create(transaction, NULL, NULL,
		S_DIRECTORY | 0755, 0, 0, NULL, &id, &fRootNode);
	if (status < B_OK)
		RETURN_ERROR(status);

	fSuperBlock.root_dir = ToBlockRun(id);

	if ((flags & VOLUME_NO_INDICES) == 0) {
		// The indices root directory will be created automatically
		// when the standard indices are created (or any other).
		Index index(this);
		status = index.Create(transaction, "name", B_STRING_TYPE);
		if (status < B_OK)
			return status;

		status = index.Create(transaction, "BEOS:APP_SIG", B_STRING_TYPE);
		if (status < B_OK)
			return status;

		status = index.Create(transaction, "last_modified", B_INT64_TYPE);
		if (status < B_OK)
			return status;

		status = index.Create(transaction, "size", B_INT64_TYPE);
		if (status < B_OK)
			return status;
	}

	status = CreateVolumeID(transaction);
	if (status < B_OK)
		return status;

	status = _EraseUnusedBootBlock();
	if (status < B_OK)
		return status;

	status = WriteSuperBlock();
	if (status < B_OK)
		return status;

	status = transaction.Done();
	if (status < B_OK)
		return status;

	Sync();

	// The volume object goes away with the caller, and nothing else deletes
	// the journal of a volume that was never mounted: without this, the
	// journal, its log flusher thread and its semaphores were left behind
	// each time a volume was initialized. It needs the block cache.
	delete fJournal;
	fJournal = NULL;

	opener.RemoveCache(true);
	return B_OK;
}


//	#pragma mark - growing


/*!	Fills in \a grown as \a superBlock of a volume of \a numBlocks blocks.
	\a superBlock's journal must be empty.
*/
static status_t
grow_super_block(const disk_super_block& superBlock, off_t numBlocks,
	disk_super_block& grown)
{
	if (numBlocks < superBlock.NumBlocks())
		return B_NOT_SUPPORTED;
	if (numBlocks > bfs_max_grown_blocks(superBlock))
		return B_DEVICE_FULL;

	const uint32 bitsPerBlock = superBlock.BlockSize() * 8;
	const off_t oldBitmapBlocks
		= divide_roundup(superBlock.NumBlocks(), bitsPerBlock);
	const off_t newBitmapBlocks = divide_roundup(numBlocks, bitsPerBlock);
	const int32 groupShift = superBlock.AllocationGroupShift();

	grown = superBlock;
	grown.num_blocks = HOST_ENDIAN_TO_BFS_INT64(numBlocks);
	grown.num_ags = HOST_ENDIAN_TO_BFS_INT32(
		divide_roundup(numBlocks, 1L << groupShift));

	if (newBitmapBlocks > oldBitmapBlocks) {
		// bfs_max_grown_blocks() made sure that the journal follows the bitmap,
		// and that it stays long enough. Its end doesn't move, and a block
		// run lies in one allocation group, so its new start does as well.
		block_run log = superBlock.log_blocks;
		const off_t added = newBitmapBlocks - oldBitmapBlocks;
		const off_t start = 1 + newBitmapBlocks;
		if ((start >> groupShift) != log.AllocationGroup())
			return B_BAD_VALUE;
		grown.log_blocks = block_run::Run(log.AllocationGroup(),
			start & ((1L << groupShift) - 1), log.Length() - added);
		grown.log_start = grown.log_end
			= HOST_ENDIAN_TO_BFS_INT64(1 + newBitmapBlocks);
	}

	if (!grown.IsValid())
		return B_BAD_VALUE;

	return B_OK;
}


/*!	Checks that the bits of the last bitmap block that lie past the end of
	the volume of \a superBlock are clear, as they become the bits of the
	new blocks. They always are, unless the bitmap is damaged.
*/
static status_t
check_bitmap_tail(const disk_super_block& superBlock, const uint8* block)
{
	const uint32 bitsPerBlock = superBlock.BlockSize() * 8;
	const off_t used = superBlock.NumBlocks() % bitsPerBlock;
	if (used == 0)
		return B_OK;

	const uint32* words = (const uint32*)block;
	for (uint32 bit = used; bit < bitsPerBlock; bit++) {
		if ((BFS_ENDIAN_TO_HOST_INT32(words[bit / 32]) & (1UL << (bit % 32)))
				!= 0) {
			FATAL(("grow: block bitmap marks blocks past the end of the "
				"volume as used\n"));
			return B_BAD_DATA;
		}
	}
	return B_OK;
}


/*!	Writes the grown volume: the new bitmap blocks, which were at the front
	of the empty journal, cleared, and then the superblock. A crash in
	between leaves the old volume, as the old superblock still has the
	journal there, empty.
*/
static status_t
write_grown_volume(int fd, const disk_super_block& superBlock,
	const disk_super_block& grown)
{
	const uint32 blockSize = superBlock.BlockSize();
	const uint32 bitsPerBlock = blockSize * 8;
	const off_t oldBitmapBlocks
		= divide_roundup(superBlock.NumBlocks(), bitsPerBlock);
	const off_t newBitmapBlocks = divide_roundup(grown.NumBlocks(), bitsPerBlock);

	if (newBitmapBlocks > oldBitmapBlocks) {
		uint8* zeroes = (uint8*)calloc(1, blockSize);
		if (zeroes == NULL)
			return B_NO_MEMORY;

		status_t status = B_OK;
		for (off_t block = 1 + oldBitmapBlocks;
				block < 1 + newBitmapBlocks; block++) {
			if (write_pos(fd, block * blockSize, zeroes, blockSize)
					!= (ssize_t)blockSize) {
				status = B_IO_ERROR;
				break;
			}
		}
		free(zeroes);
		if (status != B_OK)
			return status;
	}

	// the bitmap blocks must be on disk before the superblock points to them
	ioctl(fd, B_FLUSH_DRIVE_CACHE);

	if (write_pos(fd, 512, &grown, sizeof(disk_super_block))
			!= sizeof(disk_super_block))
		return B_IO_ERROR;

	ioctl(fd, B_FLUSH_DRIVE_CACHE);
	return B_OK;
}


static status_t
check_device_size(int fd, off_t size)
{
	DeviceOpener opener(fd, O_RDONLY);
	off_t deviceSize;
	if (opener.Device() < B_OK || opener.GetSize(&deviceSize) != B_OK)
		return B_ERROR;

	return size <= deviceSize ? B_OK : B_BAD_VALUE;
}


/*!	Grows the BFS volume on \a fd, which is not mounted, to \a size bytes.
	Its journal must be empty, as it is after a clean unmount.
*/
/*static*/ status_t
Volume::GrowUnmounted(int fd, off_t size)
{
	disk_super_block superBlock;
	status_t status = Identify(fd, &superBlock);
	if (status != B_OK)
		return status;

	if (superBlock.Flags() != SUPER_BLOCK_DISK_CLEAN
		|| superBlock.LogStart() != superBlock.LogEnd()) {
		// the journal must be replayed first, by mounting the volume
		return B_NOT_ALLOWED;
	}

	const off_t numBlocks = size / superBlock.BlockSize();
	if (numBlocks == superBlock.NumBlocks())
		return B_OK;

	status = check_device_size(fd, numBlocks * superBlock.BlockSize());
	if (status != B_OK)
		return status;

	disk_super_block grown;
	status = grow_super_block(superBlock, numBlocks, grown);
	if (status != B_OK)
		return status;

	const uint32 blockSize = superBlock.BlockSize();
	const off_t lastBitmapBlock
		= divide_roundup(superBlock.NumBlocks(), blockSize * 8);
	uint8* block = (uint8*)malloc(blockSize);
	if (block == NULL)
		return B_NO_MEMORY;
	MemoryDeleter blockDeleter(block);
	if (read_pos(fd, lastBitmapBlock * blockSize, block, blockSize)
			!= (ssize_t)blockSize)
		return B_IO_ERROR;
	status = check_bitmap_tail(superBlock, block);
	if (status != B_OK)
		return status;

	return write_grown_volume(fd, superBlock, grown);
}


/*!	Sets and clears Volume::fGrowing for Volume::Grow(); it is not set if
	the volume is frozen or checked.
*/
class Volume::GrowingState {
public:
	GrowingState(Volume* volume)
		:
		fVolume(volume),
		fSet(false)
	{
		MutexLocker locker(fVolume->fLock);
#ifdef BFS_FREEZE_SUPPORT
		MutexLocker freezeLocker(fVolume->fFreezeLock);
		if (fVolume->fFrozen)
			return;
#endif
		if (fVolume->fCheckVisitor != NULL || fVolume->fGrowing)
			return;

		fVolume->fGrowing = fSet = true;
	}

	~GrowingState()
	{
		if (!fSet)
			return;

		MutexLocker locker(fVolume->fLock);
#ifdef BFS_FREEZE_SUPPORT
		MutexLocker freezeLocker(fVolume->fFreezeLock);
#endif
		fVolume->fGrowing = false;
	}

	bool IsSet() const { return fSet; }

private:
	Volume*	fVolume;
	bool	fSet;
};


/*!	Grows the mounted volume to \a size bytes. The device must already be
	that large.
*/
status_t
Volume::Grow(off_t size)
{
	if (IsReadOnly())
		return B_READ_ONLY_DEVICE;

	const off_t numBlocks = size >> BlockShift();
	if (numBlocks == NumBlocks())
		return B_OK;

	status_t status = check_device_size(fDevice, numBlocks << BlockShift());
	if (status != B_OK)
		return status;

	// A frozen volume's journal stays locked until it thaws, and a check
	// keeps it locked until it is done: don't wait for either, least of all
	// with the volume lock held, which bfs_read_fs_stat() needs. fGrowing
	// keeps both from starting until the allocator has the grown volume.
	GrowingState growing(this);
	if (!growing.IsSet())
		return B_BUSY;

	MutexLocker volumeLocker(Lock());

	// Flushing starts writing the log entries back, but some may still be
	// on their way to disk; their blocks must be home before the log can
	// be cut.
	for (int32 tries = 0;; tries++) {
		status = fJournal->FlushLogAndLockJournal();
		if (status != B_OK)
			return status;
		if (fJournal->IsEmpty())
			break;

		fJournal->Unlock(NULL, true);
		if (tries == 100)
			return B_BUSY;
		snooze(50000);
	}

	// The journal is empty now, and no transaction can start
	disk_super_block grown;
	status = grow_super_block(fSuperBlock, numBlocks, grown);
	if (status == B_OK) {
		const off_t lastBitmapBlock = NumBitmapBlocks();
		const uint8* block;
		status = block_cache_get_etc(fBlockCache, lastBitmapBlock,
			(const void**)&block);
		if (status == B_OK) {
			status = check_bitmap_tail(fSuperBlock, block);
			block_cache_put(fBlockCache, lastBitmapBlock);
		}
	}
	if (status == B_OK)
		status = block_cache_set_num_blocks(fBlockCache, numBlocks);
	if (status == B_OK)
		status = write_grown_volume(fDevice, fSuperBlock, grown);
	if (status != B_OK) {
		fJournal->Unlock(NULL, true);
		return status;
	}

	// the new bitmap blocks were written past the cache, which holds none
	// of them as they used to be journal blocks; make sure of that
	const off_t oldBitmapBlocks = NumBitmapBlocks();
	block_cache_discard(fBlockCache, 1 + oldBitmapBlocks,
		divide_roundup(numBlocks, BlockSize() * 8) - oldBitmapBlocks);

	fSuperBlock = grown;
	fLogStart = fSuperBlock.LogStart();
	fLogEnd = fSuperBlock.LogEnd();
	fJournal->LogResized();

	volumeLocker.Unlock();

	// Let the allocator see the new allocation groups and free blocks. The
	// journal stays locked until it does, so that no transaction meets the
	// old groups in the grown volume.
	status = fBlockAllocator.Reinitialize();
	fJournal->Unlock(NULL, true);
	if (status != B_OK) {
		// the volume has grown, but the allocator can't be used anymore
		char what[96];
		snprintf(what, sizeof(what), "the block bitmap of the grown volume "
			"could not be read back: %s", strerror(status));
		Panic(what, -1, -1, __func__);
	}
	return status;
}


/*!	Erase the first boot block, as we don't use it and there
 *	might be leftovers from other file systems. This can cause
 *	confusion for identifying the partition if not erased.
 */
status_t
Volume::_EraseUnusedBootBlock()
{
	const int32 blockSize = 512;
	const char emptySector[blockSize] = { 0 };
	// Erase boot block if any
	if (write_pos(fDevice, 0, emptySector, blockSize) != blockSize)
		return B_IO_ERROR;
	// Erase ext2 superblock if any
	if (write_pos(fDevice, 1024, emptySector, blockSize) != blockSize)
		return B_IO_ERROR;

	return B_OK;
}

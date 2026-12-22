/*
 * Copyright 2002-2020, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Andreas Henriksson, sausageboy@gmail.com
 * This file may be used under the terms of the MIT License.
 */


//! File system error checking


#include "CheckVisitor.h"

#include "BlockAllocator.h"
#include "BPlusTree.h"
#include "Index.h"
#include "Inode.h"
#include "Volume.h"


struct check_index {
	check_index()
		:
		inode(NULL)
	{
	}

	char				name[B_FILE_NAME_LENGTH];
	block_run			run;
	Inode*				inode;
};


/*!	A block run of a data stream that the repair has to deal with, once the
	block bitmap is right: an invalid one, where the stream is cut off, or
	one that shares blocks with another node, which gets a copy of its own.
	The run is found again through its place in the stream: \a where, and
	\a index (and \a subIndex) in the array the run is in.
*/
struct stream_repair {
	ino_t		inode;
	block_run	run;
	off_t		offset;
		// where the run's data begins in the stream
	uint8		kind;
	uint8		where;
	int32		index;
	int32		subIndex;
	uint8*		own;
		// a copy: the blocks of the run no other node uses
};

enum {
	kRepairCut = 0,
	kRepairCopy
};

enum {
	kStreamDirect = 0,
		// data->direct[index]
	kStreamIndirectArray,
		// data->indirect
	kStreamIndirect,
		// entry index of the indirect array
	kStreamDoubleArray,
		// data->double_indirect
	kStreamDoubleArrayEntry,
		// entry index of the double indirect array
	kStreamDouble
		// entry subIndex of the array in entry index of the double indirect
		// array
};


CheckVisitor::CheckVisitor(Volume* volume)
	:
	FileSystemVisitor(volume),
	fCheckBitmap(NULL),
	fChangedBitmap(NULL),
	fSkipInode(-1),
	fRecoveredOrphans(0),
	fRepairs(NULL),
	fRepairCount(0),
	fRepairCapacity(0),
	fStopStream(false)
{
}


CheckVisitor::~CheckVisitor()
{
	free(fCheckBitmap);
	free(fChangedBitmap);
	_FreeRepairs();
}


status_t
CheckVisitor::StartBitmapPass()
{
	if (!_ControlValid())
		return B_BAD_VALUE;

	// Lock the volume's journal and block allocator
	GetVolume()->GetJournal(0)->Lock(NULL, true);
	recursive_lock_lock(&GetVolume()->Allocator().Lock());

	size_t size = _BitmapSize();
	fCheckBitmap = (uint32*)malloc(size);
	fChangedBitmap = (uint32*)calloc(1, size);
	if (fCheckBitmap == NULL || fChangedBitmap == NULL) {
		free(fCheckBitmap);
		free(fChangedBitmap);
		fCheckBitmap = fChangedBitmap = NULL;
		recursive_lock_unlock(&GetVolume()->Allocator().Lock());
		GetVolume()->GetJournal(0)->Unlock(NULL, true);
		return B_NO_MEMORY;
	}

	memset(&Control().stats, 0, sizeof(check_control::stats));

	// initialize bitmap
	memset(fCheckBitmap, 0, size);
	for (off_t block = GetVolume()->ToBlock(GetVolume()->Log())
		+ GetVolume()->Log().Length(); block-- > 0;) {
		_SetCheckBitmapAt(block);
	}

	Control().pass = BFS_CHECK_PASS_BITMAP;
	Control().stats.block_size = GetVolume()->BlockSize();

	// TODO: check reserved area in bitmap!

	uint32 flags = VISIT_REGULAR | VISIT_REMOVED | VISIT_ATTRIBUTE_DIRECTORIES;

	if (!GetVolume()->Indices().IsZero())
		flags |= VISIT_INDICES;

	status_t status = Start(flags);
	if (status != B_OK) {
		Stop();
		free(fCheckBitmap);
		fCheckBitmap = NULL;
		recursive_lock_unlock(&GetVolume()->Allocator().Lock());
		GetVolume()->GetJournal(0)->Unlock(NULL, true);
	}

	return status;
}


status_t
CheckVisitor::WriteBackCheckBitmap()
{
	if (GetVolume()->IsReadOnly())
		return B_OK;

	// Nodes in blocks the check did not reach belong to no directory any
	// more (one whose B+tree was broken, for example): put them back before
	// their blocks would be freed. This allocates and frees blocks, so it
	// has to happen before the changed blocks are merged below.
	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) != 0)
		_RecoverOrphans();
	else {
		ino_t* orphans;
		int32 count;
		if (_FindOrphans(&orphans, &count) == B_OK) {
			if (count > 0) {
				INFORM(("check: %" B_PRId32 " nodes are in no directory; a "
					"repair puts them back\n", count));
			}
			free(orphans);
		}
	}

	// Blocks that were allocated or freed while we checked keep the state
	// they have now: the check may have passed their file before (or, freed,
	// after) the change. The checking thread itself can change them, as
	// checkfs writing its output to the volume it checks; other threads wait
	// for the journal lock.
	size_t size = _BitmapSize();
	if (fChangedBitmap != NULL) {
		size_t blockSize = GetVolume()->BlockSize();
		size_t wordsPerBlock = blockSize / sizeof(uint32);
		for (size_t bitmapBlock = 0; bitmapBlock * blockSize < size;
				bitmapBlock++) {
			size_t first = bitmapBlock * wordsPerBlock;
			size_t end = min_c(first + wordsPerBlock, size / sizeof(uint32));
			bool changed = false;
			for (size_t i = first; i < end && !changed; i++)
				changed = fChangedBitmap[i] != 0;
			if (!changed)
				continue;

			CachedBlock cached(GetVolume());
			status_t status = cached.SetTo(1 + bitmapBlock);
			if (status != B_OK) {
				FATAL(("could not read bitmap block %" B_PRIuSIZE ": %s\n",
					1 + bitmapBlock, strerror(status)));
				return status;
			}
			const uint32* current = (const uint32*)cached.Block();
			for (size_t i = first; i < end; i++) {
				uint32 mask = fChangedBitmap[i];
				fCheckBitmap[i] = (fCheckBitmap[i] & ~mask)
					| (current[i - first] & mask);
			}
		}
	}

	// calculate the number of used blocks in the check bitmap
	off_t usedBlocks = 0LL;

	// TODO: update the allocation groups used blocks info
	for (uint32 i = size >> 2; i-- > 0;) {
		uint32 compare = 1;
		// Count the number of bits set
		for (int16 j = 0; j < 32; j++, compare <<= 1) {
			if ((compare & fCheckBitmap[i]) != 0)
				usedBlocks++;
		}
	}

	Control().stats.freed = GetVolume()->UsedBlocks() - usedBlocks
		+ Control().stats.missing;
	if (Control().stats.freed < 0)
		Control().stats.freed = 0;

	// Should we fix errors? Were there any errors we can fix?
	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) != 0
		&& (Control().stats.freed != 0 || Control().stats.missing != 0)) {
		// If so, write the check bitmap back over the original one,
		// and use transactions here to play safe - we even use several
		// transactions, so that we don't blow the maximum log size
		// on large disks, since we don't need to make this atomic.
#if 0
		// prints the blocks that differ
		off_t block = 0;
		for (int32 i = 0; i < fNumGroups; i++) {
			AllocationBlock cached(fVolume);
			for (uint32 j = 0; j < fGroups[i].NumBlocks(); j++) {
				cached.SetTo(fGroups[i], j);
				for (uint32 k = 0; k < cached.NumBlockBits(); k++) {
					if (cached.IsUsed(k) != _CheckBitmapIsUsedAt(block)) {
						dprintf("differ block %lld (should be %d)\n", block,
							_CheckBitmapIsUsedAt(block));
					}
					block++;
				}
			}
		}
#endif

		GetVolume()->SuperBlock().used_blocks
			= HOST_ENDIAN_TO_BFS_INT64(usedBlocks);

		size_t blockSize = GetVolume()->BlockSize();
		off_t numBitmapBlocks = GetVolume()->NumBitmapBlocks();

		for (uint32 i = 0; i < numBitmapBlocks; i += 512) {
			Transaction transaction(GetVolume(), 1 + i);

			uint32 blocksToWrite = 512;
			if (blocksToWrite + i > numBitmapBlocks)
				blocksToWrite = numBitmapBlocks - i;

			status_t status = transaction.WriteBlocks(1 + i,
				(uint8*)fCheckBitmap + i * blockSize, blocksToWrite);
			if (status < B_OK) {
				FATAL(("error writing bitmap: %s\n", strerror(status)));
				return status;
			}
			transaction.Done();
		}

		// The allocator still has the free ranges of the bitmap as it was;
		// blocks that were missing in it might be handed out again.
		GetVolume()->Allocator().RescanGroups();
	}

	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) != 0)
		_RepairStreams();

	return B_OK;
}


/*!	Collects the nodes in blocks that are allocated on disk but were not
	reached by the check: nodes that are in no directory. Blocks that changed
	while the check ran are left out; the check might just not have seen
	their node yet.
*/
status_t
CheckVisitor::_FindOrphans(ino_t** _orphans, int32* _count)
{
	Volume* volume = GetVolume();
	size_t blockSize = volume->BlockSize();
	size_t wordsPerBlock = blockSize / sizeof(uint32);
	size_t words = _BitmapSize() / sizeof(uint32);

	ino_t* orphans = NULL;
	int32 count = 0;
	int32 capacity = 0;

	CachedBlock bitmap(volume);
	CachedBlock cached(volume);
	for (size_t bitmapBlock = 0; bitmapBlock * wordsPerBlock < words;
			bitmapBlock++) {
		status_t status = bitmap.SetTo(1 + bitmapBlock);
		if (status != B_OK) {
			free(orphans);
			return status;
		}
		const uint32* onDisk = (const uint32*)bitmap.Block();

		size_t first = bitmapBlock * wordsPerBlock;
		size_t end = min_c(first + wordsPerBlock, words);
		for (size_t i = first; i < end; i++) {
			uint32 unreached = BFS_ENDIAN_TO_HOST_INT32(onDisk[i - first])
				& ~BFS_ENDIAN_TO_HOST_INT32(fCheckBitmap[i]);
			if (fChangedBitmap != NULL)
				unreached &= ~BFS_ENDIAN_TO_HOST_INT32(fChangedBitmap[i]);

			while (unreached != 0) {
				int bit = __builtin_ctz(unreached);
				unreached &= unreached - 1;

				off_t block = (off_t)i * 32 + bit;
				if (!volume->IsValidInodeBlock(block)
					|| cached.SetTo(block) != B_OK) {
					continue;
				}

				const bfs_inode* node = (const bfs_inode*)cached.Block();
				if (node->InitCheck(volume) != B_OK
					|| volume->ToBlock(node->inode_num) != block) {
					continue;
				}

				if (count == capacity) {
					capacity = capacity == 0 ? 32 : capacity * 2;
					ino_t* newOrphans = (ino_t*)realloc(orphans,
						capacity * sizeof(ino_t));
					if (newOrphans == NULL) {
						free(orphans);
						return B_NO_MEMORY;
					}
					orphans = newOrphans;
				}
				orphans[count++] = block;
			}
		}
	}

	*_orphans = orphans;
	*_count = count;
	return B_OK;
}


/*!	Puts nodes that are in no directory back: into the directory their node
	names as parent, as long as that one is reached, or into "lost+found".
	Attribute directories and attributes come back with the node they
	belong to. Nothing is freed here; what stays unreached (index nodes, or
	attributes of nothing) is freed with the rest of the unreached blocks.
*/
status_t
CheckVisitor::_RecoverOrphans()
{
	ino_t* orphans;
	int32 count;
	status_t status = _FindOrphans(&orphans, &count);
	if (status != B_OK || count == 0)
		return status;

	Volume* volume = GetVolume();
	ino_t* parents = (ino_t*)malloc(count * sizeof(ino_t));
	uint32* modes = (uint32*)malloc(count * sizeof(uint32));
	bool* done = (bool*)calloc(count, sizeof(bool));
	if (parents == NULL || modes == NULL || done == NULL) {
		free(orphans);
		free(parents);
		free(modes);
		free(done);
		return B_NO_MEMORY;
	}

	CachedBlock cached(volume);
	for (int32 i = 0; i < count; i++) {
		if (cached.SetTo(orphans[i]) != B_OK) {
			done[i] = true;
			continue;
		}
		const bfs_inode* node = (const bfs_inode*)cached.Block();
		parents[i] = volume->ToVnode(node->parent);
		modes[i] = node->Mode();
		if ((modes[i] & S_INDEX_DIR) != 0)
			done[i] = true;
	}
	cached.Unset();

	INFORM(("check: %" B_PRId32 " nodes are in no directory\n", count));

	while (true) {
		bool progress = false;
		for (int32 i = 0; i < count; i++) {
			if (done[i] || !_CheckBitmapIsUsedAt(parents[i]))
				continue;

			done[i] = true;
			progress = true;

			if ((modes[i] & (S_ATTR_DIR | S_ATTR)) != 0) {
				// it belongs to a node that is reached now
				Vnode vnode;
				Inode* inode;
				if (_OpenOrphan(orphans[i], vnode, &inode) == B_OK)
					_CheckInodeBlocks(inode, NULL);
				continue;
			}

			_RestoreOrphan(orphans[i], parents[i]);
		}
		if (progress)
			continue;

		// Nothing left goes back to where it was: move the first remaining
		// node to lost+found, directories first, as their contents can then
		// go back into them.
		int32 next = -1;
		for (int32 i = 0; i < count; i++) {
			if (done[i] || (modes[i] & (S_ATTR_DIR | S_ATTR)) != 0)
				continue;
			if (next < 0 || (S_ISDIR(modes[i]) && !S_ISDIR(modes[next])))
				next = i;
		}
		if (next < 0)
			break;

		done[next] = true;
		_RestoreOrphan(orphans[next], -1);
	}

	free(orphans);
	free(parents);
	free(modes);
	free(done);
	return B_OK;
}


/*!	Links the node into the directory, or into lost+found if that is not
	possible (\a directoryID is -1, no directory, or another node has its
	name there), and marks its blocks as used.
*/
status_t
CheckVisitor::_RestoreOrphan(ino_t id, ino_t directoryID)
{
	Volume* volume = GetVolume();

	Vnode vnode;
	Inode* inode;
	status_t status = _OpenOrphan(id, vnode, &inode);
	if (status != B_OK) {
		FATAL(("check: could not open node %" B_PRIdINO " that is in no "
			"directory: %s\n", id, strerror(status)));
		return status;
	}

	char name[B_FILE_NAME_LENGTH];
	bool hasName = inode->GetName(name) == B_OK && name[0] != '\0'
		&& strcmp(name, ".") != 0 && strcmp(name, "..") != 0
		&& strchr(name, '/') == NULL;

	bool linked = false;
	if (hasName && directoryID >= 0) {
		Vnode directoryVnode(volume, directoryID);
		Inode* directory;
		if (directoryVnode.Get(&directory) == B_OK && directory->IsDirectory()
			&& directory->Tree() != NULL) {
			off_t existing;
			status = directory->Tree()->Find((const uint8*)name,
				(uint16)strlen(name), &existing);
			if (status == B_OK && existing == id)
				linked = true;
			else if (status == B_ENTRY_NOT_FOUND) {
				linked = _LinkOrphan(directory, inode, name, false) == B_OK;
				if (linked) {
					INFORM(("check: node %" B_PRIdINO " is \"%s\" in %"
						B_PRIdINO " again\n", id, name, directoryID));
				}
			}
		}
	}

	if (!linked) {
		Vnode lostAndFoundVnode;
		Inode* lostAndFound;
		status = _GetLostAndFound(lostAndFoundVnode, &lostAndFound);
		if (status != B_OK) {
			FATAL(("check: no lost+found for node %" B_PRIdINO ": %s\n", id,
				strerror(status)));
			return status;
		}

		char newName[B_FILE_NAME_LENGTH];
		off_t existing;
		if (hasName && lostAndFound->Tree()->Find((const uint8*)name,
				(uint16)strlen(name), &existing) == B_ENTRY_NOT_FOUND) {
			strlcpy(newName, name, sizeof(newName));
		} else if (hasName) {
			snprintf(newName, sizeof(newName), "%.*s-%" B_PRIdINO,
				(int)(B_FILE_NAME_LENGTH - 24), name, id);
		} else
			snprintf(newName, sizeof(newName), "%" B_PRIdINO, id);

		status = _LinkOrphan(lostAndFound, inode, newName,
			!hasName || strcmp(name, newName) != 0);
		if (status != B_OK) {
			FATAL(("check: could not put node %" B_PRIdINO " into "
				"lost+found: %s\n", id, strerror(status)));
			return status;
		}
		INFORM(("check: node %" B_PRIdINO " is \"lost+found/%s\"\n", id,
			newName));
	}

	fRecoveredOrphans++;
	return _CheckInodeBlocks(inode, NULL);
}


status_t
CheckVisitor::_OpenOrphan(ino_t id, Vnode& vnode, Inode** _inode)
{
	status_t status = vnode.SetTo(GetVolume(), id);
	if (status == B_BAD_DATA) {
		// A directory whose B+tree is broken cannot be opened: give it an
		// empty one. Its entries come back from their own nodes, which name
		// the directory as their parent.
		status = _ResetTree(id);
		if (status == B_OK)
			status = vnode.SetTo(GetVolume(), id);
	}
	if (status != B_OK)
		return status;

	return vnode.Get(_inode);
}


/*!	Writes the header and the empty root node of a B+tree over the start of
	the data stream of \a raw, a directory that is not published.
*/
status_t
CheckVisitor::_WriteEmptyTree(Inode* raw, int32 nodeSize)
{
	Volume* volume = GetVolume();
	if (raw->Node().InitCheck(volume) != B_OK || !raw->IsDirectory()
		|| raw->IsIndex() || raw->Size() < 2 * nodeSize) {
		return B_BAD_DATA;
	}

	FATAL(("check: the B+tree of directory %" B_PRIdINO " is broken; it "
		"gets an empty one\n", raw->ID()));

	Transaction transaction(volume, raw->BlockNumber());
	CachedBlock cached(volume);
	for (off_t offset = 0; offset < 2 * nodeSize; offset += nodeSize) {
		block_run run;
		off_t fileOffset;
		status_t status = raw->FindBlockRun(offset, run, fileOffset);
		if (status != B_OK)
			return status;

		off_t block = volume->ToBlock(run)
			+ (offset - fileOffset) / volume->BlockSize();
		status = cached.SetToWritable(transaction, block);
		if (status != B_OK)
			return status;

		uint8* data = cached.WritableBlock()
			+ (offset - fileOffset) % volume->BlockSize();
		if (offset == 0) {
			bplustree_header* header = (bplustree_header*)data;
			memset(header, 0, sizeof(bplustree_header));
			header->magic = HOST_ENDIAN_TO_BFS_INT32(BPLUSTREE_MAGIC);
			header->node_size = HOST_ENDIAN_TO_BFS_INT32(nodeSize);
			header->max_number_of_levels = HOST_ENDIAN_TO_BFS_INT32(1);
			header->data_type
				= HOST_ENDIAN_TO_BFS_INT32(BPLUSTREE_STRING_TYPE);
			header->root_node_pointer = HOST_ENDIAN_TO_BFS_INT64(nodeSize);
			header->free_node_pointer
				= HOST_ENDIAN_TO_BFS_INT64((uint64)BPLUSTREE_NULL);
			header->maximum_size = HOST_ENDIAN_TO_BFS_INT64(raw->Size());
		} else
			((bplustree_node*)data)->Initialize();
		cached.Unset();
	}
	return transaction.Done();
}


/*!	Writes an empty B+tree over the broken one of the directory \a id, which
	cannot be opened: its header and root node, at the start of its data
	stream. Then shrinks the stream to that and adds "." and "..".
*/
status_t
CheckVisitor::_ResetTree(ino_t id)
{
	Volume* volume = GetVolume();
	const int32 nodeSize = BPLUSTREE_NODE_SIZE;

	Inode* raw = new(std::nothrow) Inode(volume, id);
	if (raw == NULL)
		return B_NO_MEMORY;

	status_t status = _WriteEmptyTree(raw, nodeSize);
	delete raw;
	if (status != B_OK)
		return status;

	// It can be opened now; drop the rest of the old tree, and add the
	// entries every directory has
	Vnode vnode(volume, id);
	Inode* inode;
	status = vnode.Get(&inode);
	if (status != B_OK)
		return status;

	Transaction treeTransaction(volume, inode->BlockNumber());
	inode->WriteLockInTransaction(treeTransaction);

	CachedBlock header(volume);
	{
		block_run run;
		off_t fileOffset;
		status = inode->FindBlockRun(0, run, fileOffset);
		if (status == B_OK)
			status = header.SetToWritable(treeTransaction, run);
		if (status != B_OK)
			return status;
		((bplustree_header*)header.WritableBlock())->maximum_size
			= HOST_ENDIAN_TO_BFS_INT64(2 * nodeSize);
		header.Unset();
	}
	status = inode->SetFileSize(treeTransaction, 2 * nodeSize);
	if (status == B_OK) {
		BPlusTree* tree = inode->Tree();
		status = tree->SetTo(inode);
		if (status == B_OK)
			status = tree->Insert(treeTransaction, ".", id);
		if (status == B_OK)
			status = tree->Insert(treeTransaction, "..", inode->ParentID());
	}
	if (status == B_OK)
		status = inode->WriteBack(treeTransaction);
	if (status == B_OK)
		status = treeTransaction.Done();
	return status;
}


status_t
CheckVisitor::_LinkOrphan(Inode* directory, Inode* inode, const char* name,
	bool rename)
{
	Volume* volume = GetVolume();
	Transaction transaction(volume, directory->BlockNumber());
	directory->WriteLockInTransaction(transaction);
	inode->WriteLockInTransaction(transaction);

	status_t status = directory->Tree()->Insert(transaction, name,
		inode->ID());
	if (status == B_OK && rename) {
		char oldName[B_FILE_NAME_LENGTH];
		bool hadName = inode->GetName(oldName) == B_OK;
		status = inode->SetName(transaction, name);
		if (status == B_OK) {
			Index index(volume);
			if (hadName)
				index.UpdateName(transaction, oldName, name, inode);
			else
				index.InsertName(transaction, name, inode);
		}
	}
	if (status == B_OK && inode->ParentID() != directory->ID()) {
		inode->Parent() = directory->BlockRun();
		if (inode->IsDirectory() && inode->Tree() != NULL) {
			status = inode->Tree()->Replace(transaction, (const uint8*)"..",
				2, directory->ID());
		}
	}
	if (status == B_OK)
		status = inode->WriteBack(transaction);
	if (status == B_OK)
		status = transaction.Done();
	if (status != B_OK)
		return status;

	entry_cache_add(volume->ID(), directory->ID(), name, inode->ID());
	notify_entry_created(volume->ID(), directory->ID(), name, inode->ID());
	return B_OK;
}


status_t
CheckVisitor::_GetLostAndFound(Vnode& vnode, Inode** _directory)
{
	Volume* volume = GetVolume();
	static const char* kName = "lost+found";

	Vnode rootVnode(volume, volume->Root());
	Inode* root;
	status_t status = rootVnode.Get(&root);
	if (status != B_OK)
		return status;

	off_t id;
	status = root->Tree()->Find((const uint8*)kName, strlen(kName), &id);
	if (status == B_OK) {
		status = vnode.SetTo(volume, id);
		if (status == B_OK)
			status = vnode.Get(_directory);
		if (status == B_OK && !(*_directory)->IsDirectory())
			status = B_NOT_A_DIRECTORY;
		return status;
	}
	if (status != B_ENTRY_NOT_FOUND)
		return status;

	Transaction transaction(volume, root->BlockNumber());
	status = Inode::Create(transaction, root, kName, S_DIRECTORY | 0700, 0, 0,
		NULL, &id);
	if (status != B_OK)
		return status;
	put_vnode(volume->FSVolume(), id);

	status = transaction.Done();
	if (status != B_OK)
		return status;

	entry_cache_add(volume->ID(), root->ID(), kName, id);
	notify_entry_created(volume->ID(), root->ID(), kName, id);

	status = vnode.SetTo(volume, id);
	if (status == B_OK)
		status = vnode.Get(_directory);
	if (status == B_OK)
		_CheckInodeBlocks(*_directory, kName);
	return status;
}


/*!	Called by the block allocator, with its lock held, for every run it
	allocates or frees while the volume is checked.
*/
void
CheckVisitor::BlocksChanged(off_t block, uint32 length)
{
	if (fChangedBitmap == NULL)
		return;

	off_t numBlocks = GetVolume()->NumBlocks();
	for (; length > 0 && block < numBlocks; block++, length--) {
		fChangedBitmap[block >> 5]
			|= HOST_ENDIAN_TO_BFS_INT32(1UL << (block & 0x1f));
	}
}


status_t
CheckVisitor::StartIndexPass()
{
	// if we don't have indices to rebuild, this pass is done
	if (indices.IsEmpty())
		return B_ENTRY_NOT_FOUND;

	Control().pass = BFS_CHECK_PASS_INDEX;

	status_t status = _PrepareIndices();
	if (status != B_OK) {
		Control().status = status;
		return status;
	}

	status = Start(VISIT_REGULAR);
	if (status != B_OK) {
		Control().status = status;
		return status;
	}
	return Next();
}


status_t
CheckVisitor::StopChecking()
{
	if (GetVolume()->IsReadOnly()) {
		// We can't fix errors on this volume
		Control().flags = 0;
	}

	if (Control().status != B_ENTRY_NOT_FOUND)
		FATAL(("CheckVisitor didn't run through\n"));

	_FreeIndices();
	_FreeRepairs();

	free(fChangedBitmap);
	fChangedBitmap = NULL;

	recursive_lock_unlock(&GetVolume()->Allocator().Lock());
	GetVolume()->GetJournal(0)->Unlock(NULL, true);
	return B_OK;
}


status_t
CheckVisitor::VisitDirectoryEntry(Inode* inode, Inode* parent,
	const char* treeName)
{
	Control().inode = inode->ID();
	Control().mode = inode->Mode();

	if (Pass() != BFS_CHECK_PASS_BITMAP)
		return B_OK;

	// check if the inode's name is the same as in the b+tree
	if (inode->IsRegularNode()) {
		char localName[B_FILE_NAME_LENGTH];
		bool hasName = false;
		{
			RecursiveLocker locker(inode->SmallDataLock());
			NodeGetter node(GetVolume());
			status_t status = node.SetTo(inode);
			if (status != B_OK) {
				Control().errors |= BFS_COULD_NOT_OPEN;
				Control().status = status;
				return B_OK;
			}

			const char* name = inode->Name(node.Node());
			if (name != NULL) {
				strlcpy(localName, name, sizeof(localName));
				hasName = true;
			}
		}

		if (!hasName || strcmp(localName, treeName)) {
			Control().errors |= BFS_NAMES_DONT_MATCH;
			FATAL(("Names differ: tree \"%s\", inode \"%s\"\n", treeName,
				hasName ? localName : "(none)"));

			if (hasName && !inode->IsContainer()
				&& _IsStaleEntry(inode, localName)) {
				// BFS has no hard links: this entry was left behind when its
				// own inode was freed, and the block got reused for the inode
				// that another entry, with the inode's name, points to.
				// Renaming the inode would only move the mismatch to that
				// entry; remove this one instead. The inode is checked
				// through its other entry, so skip it here.
				FATAL(("Stale entry \"%s\" points to inode %" B_PRIdINO
					" \"%s\"\n", treeName, inode->ID(), localName));
				fSkipInode = inode->ID();
				if ((Control().flags & BFS_FIX_NAME_MISMATCHES) != 0) {
					status_t status = _RemoveInvalidNode(parent, parent->Tree(),
						NULL, treeName);
					if (status != B_OK)
						Control().status = status;
				}
				return B_OK;
			}

			if ((Control().flags & BFS_FIX_NAME_MISMATCHES) != 0) {
				// Rename the inode
				Transaction transaction(GetVolume(), inode->BlockNumber());

				// Note, this may need extra blocks, but the inode will
				// only be checked afterwards, so that it won't be lost
				status_t status = inode->SetName(transaction, treeName);
				if (status == B_OK)
					status = inode->WriteBack(transaction);
				if (status == B_OK)
					status = transaction.Done();
				if (status != B_OK) {
					Control().status = status;
					return B_OK;
				}
			}
		}
	}

	// Check for the correct mode of the node (if the mode of the
	// file don't fit to its parent, there is a serious problem)
	if (((parent->Mode() & S_ATTR_DIR) != 0
			&& !inode->IsAttribute())
		|| ((parent->Mode() & S_INDEX_DIR) != 0
			&& !inode->IsIndex())
		|| (is_directory(parent->Mode())
			&& !inode->IsRegularNode())) {
		FATAL(("inode at %" B_PRIdOFF " is of wrong type: %o (parent "
			"%o at %" B_PRIdOFF ")!\n", inode->BlockNumber(),
			inode->Mode(), parent->Mode(), parent->BlockNumber()));

		// if we are allowed to fix errors, we should remove the file
		if ((Control().flags & BFS_REMOVE_WRONG_TYPES) != 0
			&& (Control().flags & BFS_FIX_BITMAP_ERRORS) != 0) {
			Control().status = _RemoveInvalidNode(parent, NULL, inode,
				treeName);
		} else
			Control().status = B_ERROR;

		Control().errors |= BFS_WRONG_TYPE;
	}
	return B_OK;
}


bool
CheckVisitor::ShouldVisitAttributes(Inode* inode)
{
	// not when reached through a stale entry (see VisitDirectoryEntry())
	return fSkipInode != inode->ID();
}


status_t
CheckVisitor::VisitInode(Inode* inode, const char* treeName)
{
	Control().inode = inode->ID();
	Control().mode = inode->Mode();
		// (we might have set these in VisitDirectoryEntry already)

	if (fSkipInode == inode->ID()) {
		// reached through a stale entry (see VisitDirectoryEntry())
		fSkipInode = -1;
		if (treeName != NULL)
			strlcpy(Control().name, treeName, sizeof(Control().name));
		Control().status = B_OK;
		return B_OK;
	}

	// set name
	if (treeName == NULL) {
		if (inode->GetName(Control().name) < B_OK) {
			if (inode->IsContainer())
				strcpy(Control().name, "(dir has no name)");
			else
				strcpy(Control().name, "(node has no name)");
		}
	} else
		strcpy(Control().name, treeName);

	status_t status = B_OK;

	switch (Pass()) {
		case BFS_CHECK_PASS_BITMAP:
		{
			status = _CheckInodeBlocks(inode, NULL);
			if (status != B_OK)
				return status;

			// Check the B+tree as well
			if (inode->IsContainer()) {
				bool repairErrors = (Control().flags & BFS_FIX_BPLUSTREES) != 0;
				bool errorsFound = false;

				status = inode->Tree()->Validate(repairErrors, errorsFound);

				if (errorsFound) {
					Control().errors |= BFS_INVALID_BPLUSTREE;
					if (inode->IsIndex() && treeName != NULL && repairErrors) {
						// We completely rebuild corrupt indices
						check_index* index = new(std::nothrow) check_index;
						if (index == NULL)
							return B_NO_MEMORY;

						strlcpy(index->name, treeName, sizeof(index->name));
						index->run = inode->BlockRun();
						Indices().Push(index);
					}
				}
			}

			break;
		}

		case BFS_CHECK_PASS_INDEX:
			status = _AddInodeToIndex(inode);
			break;
	}

	Control().status = status;
	return B_OK;
}


status_t
CheckVisitor::OpenInodeFailed(status_t reason, ino_t id, Inode* parent,
		char* treeName, TreeIterator* iterator)
{
	FATAL(("Could not open inode at %" B_PRIdOFF ": %s\n", id,
		strerror(reason)));

	if (treeName != NULL)
		strlcpy(Control().name, treeName, B_FILE_NAME_LENGTH);
	else
		strcpy(Control().name, "(node has no name)");

	Control().inode = id;
	Control().mode = 0;
	Control().errors |= BFS_COULD_NOT_OPEN;

	// TODO: check other error codes; B_IO_ERROR might be a temporary
	// issue, so it should be guarded by a force mode
	if (reason == B_BAD_VALUE || reason == B_BAD_DATA || reason == B_IO_ERROR) {
		// Remove inode from the tree if we can
		if (parent != NULL && iterator != NULL
			&& (Control().flags & BFS_REMOVE_INVALID) != 0) {
			Control().status = _RemoveInvalidNode(parent, iterator->Tree(),
				NULL, treeName);
		} else
			Control().status = B_ERROR;
	} else {
		Control().status = B_OK;
	}

	// report this node now; visiting the next one would overwrite its name
	return kReturnFailure;
}


status_t
CheckVisitor::OpenRemovedInodeFailed(status_t reason, Inode* inode)
{
	// The thread that frees the inode waits for the journal, and frees the
	// inode's blocks once we are done. If they were not in our bitmap, a repair
	// would free them first, and they could be in use again by then.
	return _CheckInodeBlocks(inode, NULL);
}


status_t
CheckVisitor::OpenBPlusTreeFailed(Inode* inode)
{
	FATAL(("Could not open b+tree from inode at %" B_PRIdOFF "\n",
		inode->ID()));
	return B_OK;
}


status_t
CheckVisitor::TreeIterationFailed(status_t reason, Inode* parent)
{
	// Iterating over the B+tree failed - we let the checkfs run
	// fail completely, as we would delete all files we cannot
	// access.
	// TODO: maybe have a force parameter that actually does that.
	// TODO: we also need to be able to repair broken B+trees!
	return reason;
}


/*!	Returns whether the entry that points to \a inode is not its own: the
	inode's parent directory has an entry with the inode's name, \a localName,
	that points to the inode, too.
*/
bool
CheckVisitor::_IsStaleEntry(Inode* inode, const char* localName)
{
	Vnode vnode(GetVolume(), inode->Parent());
	Inode* owner;
	if (vnode.Get(&owner) != B_OK || !owner->IsContainer())
		return false;

	InodeReadLocker locker(owner);
	BPlusTree* tree = owner->Tree();
	if (tree == NULL)
		return false;

	off_t id;
	return tree->Find((const uint8*)localName, (uint16)strlen(localName), &id)
			== B_OK
		&& id == inode->ID();
}


status_t
CheckVisitor::_RemoveInvalidNode(Inode* parent, BPlusTree* tree,
	Inode* inode, const char* name)
{
	// It's safe to start a transaction, because Inode::Remove()
	// won't touch the block bitmap (which we hold the lock for)
	// if we set the INODE_DONT_FREE_SPACE flag - since we fix
	// the bitmap anyway.
	Transaction transaction(GetVolume(), parent->BlockNumber());
	status_t status;

	if (inode != NULL) {
		inode->Node().flags |= HOST_ENDIAN_TO_BFS_INT32(INODE_DONT_FREE_SPACE);

		status = parent->Remove(transaction, name, NULL, false, true);
	} else {
		parent->WriteLockInTransaction(transaction);

		// does the file even exist?
		off_t id;
		status = tree->Find((uint8*)name, (uint16)strlen(name), &id);
		if (status == B_OK)
			status = tree->Remove(transaction, name, id);
	}

	if (status == B_OK) {
		entry_cache_remove(GetVolume()->ID(), parent->ID(), name);
		transaction.Done();
	}

	return status;
}


bool
CheckVisitor::_ControlValid()
{
	if (Control().magic != BFS_IOCTL_CHECK_MAGIC) {
		FATAL(("invalid check_control!\n"));
		return false;
	}

	return true;
}


bool
CheckVisitor::_CheckBitmapIsUsedAt(off_t block) const
{
	size_t size = _BitmapSize();
	uint32 index = block / 32;	// 32bit resolution
	if (index > size / 4)
		return false;

	return BFS_ENDIAN_TO_HOST_INT32(fCheckBitmap[index])
		& (1UL << (block & 0x1f));
}


void
CheckVisitor::_SetCheckBitmapAt(off_t block)
{
	size_t size = _BitmapSize();
	uint32 index = block / 32;	// 32bit resolution
	if (index > size / 4)
		return;

	fCheckBitmap[index] |= HOST_ENDIAN_TO_BFS_INT32(1UL << (block & 0x1f));
}


size_t
CheckVisitor::_BitmapSize() const
{
	return GetVolume()->BlockSize() * GetVolume()->NumBitmapBlocks();
}


status_t
CheckVisitor::_CheckInodeBlocks(Inode* inode, const char* name)
{
	status_t status = _CheckAllocated(inode->BlockRun(), "inode");
	if (status != B_OK)
		return status;

	if (inode->IsSymLink() && (inode->Flags() & INODE_LONG_SYMLINK) == 0) {
		// symlinks may not have a valid data stream
		if (strlen(inode->Node().short_symlink) >= SHORT_SYMLINK_NAME_LENGTH)
			return B_BAD_DATA;

		return B_OK;
	}

	data_stream* data = &inode->Node().data;
	uint32 blockShift = GetVolume()->BlockShift();

	// When the stream is repaired, it ends before its first invalid run
	// (_CheckStreamRun() sets fStopStream): the blocks after it are not
	// marked, and become free.
	fStopStream = false;

	// check the direct range

	if (data->max_direct_range) {
		off_t offset = 0;
		for (int32 i = 0; i < NUM_DIRECT_BLOCKS; i++) {
			if (data->direct[i].IsZero())
				break;

			status = _CheckStreamRun(inode, data->direct[i], "direct",
				kStreamDirect, i, 0, offset);
			if (status < B_OK || fStopStream)
				return status;

			offset += (off_t)data->direct[i].Length() << blockShift;
			Control().stats.direct_block_runs++;
			Control().stats.blocks_in_direct
				+= data->direct[i].Length();
		}
	}

	CachedBlock cached(GetVolume());

	// check the indirect range

	if (data->max_indirect_range) {
		status = _CheckStreamRun(inode, data->indirect, "indirect",
			kStreamIndirectArray, 0, 0, data->MaxDirectRange());
		if (status != B_OK || fStopStream)
			return status;

		off_t block = GetVolume()->ToBlock(data->indirect);
		off_t offset = data->MaxDirectRange();

		for (int32 i = 0; i < data->indirect.Length(); i++) {
			status = cached.SetTo(block + i);
			if (status != B_OK)
				RETURN_ERROR(status);

			block_run* runs = (block_run*)cached.Block();
			int32 runsPerBlock = GetVolume()->BlockSize() / sizeof(block_run);
			int32 index = 0;
			for (; index < runsPerBlock; index++) {
				if (runs[index].IsZero())
					break;

				block_run run = runs[index];
				status = _CheckStreamRun(inode, run, "indirect->run",
					kStreamIndirect, i * runsPerBlock + index, 0, offset);
				if (status < B_OK || fStopStream)
					return status;

				offset += (off_t)run.Length() << blockShift;
				Control().stats.indirect_block_runs++;
				Control().stats.blocks_in_indirect
					+= run.Length();
			}
			Control().stats.indirect_array_blocks++;

			if (index < runsPerBlock)
				break;
		}
	}

	// check the double indirect range

	if (data->max_double_indirect_range) {
		status = _CheckStreamRun(inode, data->double_indirect,
			"double indirect", kStreamDoubleArray, 0, 0,
			data->MaxIndirectRange());
		if (status != B_OK || fStopStream)
			return status;

		int32 runsPerBlock;
		int32 directSize;
		int32 indirectSize;
		get_double_indirect_sizes(data->double_indirect.Length(),
			GetVolume()->BlockSize(), runsPerBlock, directSize, indirectSize);
		int32 runsPerArray = runsPerBlock * data->double_indirect.Length();

		CachedBlock cachedDirect(GetVolume());

		for (int32 indirectIndex = 0; indirectIndex < runsPerArray;
				indirectIndex++) {
			// get the indirect array block
			status = cached.SetTo(GetVolume()->ToBlock(data->double_indirect)
					+ indirectIndex / runsPerBlock);
			if (status != B_OK)
				return status;

			block_run* array = (block_run*)cached.Block();
			block_run indirect = array[indirectIndex % runsPerBlock];
			// are we finished yet?
			if (indirect.IsZero())
				return B_OK;

			off_t indirectOffset = data->MaxIndirectRange()
				+ (off_t)indirectIndex * indirectSize;
			status = _CheckStreamRun(inode, indirect, "double indirect->runs",
				kStreamDoubleArrayEntry, indirectIndex, 0, indirectOffset);
			if (status != B_OK || fStopStream)
				return status;

			int32 maxIndex
				= ((uint32)indirect.Length() << GetVolume()->BlockShift())
					/ sizeof(block_run);

			for (int32 index = 0; index < maxIndex; ) {
				status = cachedDirect.SetTo(GetVolume()->ToBlock(indirect)
						+ index / runsPerBlock);
				if (status != B_OK)
					return status;

				block_run* runs = (block_run*)cachedDirect.Block();

				do {
					// are we finished yet?
					block_run run = runs[index % runsPerBlock];
					if (run.IsZero())
						return B_OK;

					status = _CheckStreamRun(inode, run,
						"double indirect->runs->run", kStreamDouble,
						indirectIndex, index,
						indirectOffset + (off_t)index * directSize);
					if (status != B_OK || fStopStream)
						return status;

					Control().stats.double_indirect_block_runs++;
					Control().stats.blocks_in_double_indirect
						+= run.Length();
				} while ((++index % runsPerBlock) != 0);
			}

			Control().stats.double_indirect_array_blocks++;
		}
	}

	return B_OK;
}


/*!	Checks a block run of the data stream of \a inode, as _CheckAllocated()
	does. When errors are to be fixed, it remembers what the repair has to
	do: cut the stream before a run that is invalid (and sets fStopStream),
	or give the node a copy of a run whose blocks another node uses as well.
*/
status_t
CheckVisitor::_CheckStreamRun(Inode* inode, block_run run, const char* type,
	uint8 where, int32 index, int32 subIndex, off_t offset)
{
	if ((Control().flags & BFS_FIX_BITMAP_ERRORS) == 0
		|| GetVolume()->IsReadOnly()) {
		return _CheckAllocated(run, type);
	}

	stream_repair repair;
	repair.inode = inode->ID();
	repair.run = run;
	repair.offset = offset;
	repair.where = where;
	repair.index = index;
	repair.subIndex = subIndex;
	repair.own = NULL;

	if (!GetVolume()->Allocator().IsValidBlockRun(run, type)) {
		Control().errors |= BFS_INVALID_BLOCK_RUN;
		repair.kind = kRepairCut;
		_AddRepair(repair);
		fStopStream = true;
		return B_OK;
	}

	off_t start = GetVolume()->ToBlock(run);
	uint16 length = run.Length();
	bool shared = false;
	for (uint16 i = 0; i < length && !shared; i++)
		shared = _CheckBitmapIsUsedAt(start + i);
	if (!shared)
		return _CheckAllocated(run, type);

	repair.own = (uint8*)calloc(1, (length + 7) / 8);
	for (uint16 i = 0; i < length && repair.own != NULL; i++) {
		if (!_CheckBitmapIsUsedAt(start + i))
			repair.own[i / 8] |= 1 << (i % 8);
	}

	status_t status = _CheckAllocated(run, type);
	if (status != B_OK || repair.own == NULL) {
		free(repair.own);
		return status;
	}

	repair.kind = kRepairCopy;
	if (_AddRepair(repair) != B_OK)
		free(repair.own);
	return B_OK;
}


status_t
CheckVisitor::_AddRepair(const stream_repair& repair)
{
	if (fRepairCount == fRepairCapacity) {
		int32 capacity = fRepairCapacity == 0 ? 16 : fRepairCapacity * 2;
		stream_repair* repairs = (stream_repair*)realloc(fRepairs,
			capacity * sizeof(stream_repair));
		if (repairs == NULL)
			return B_NO_MEMORY;
		fRepairs = repairs;
		fRepairCapacity = capacity;
	}
	fRepairs[fRepairCount++] = repair;
	return B_OK;
}


void
CheckVisitor::_FreeRepairs()
{
	for (int32 i = 0; i < fRepairCount; i++)
		free(fRepairs[i].own);
	free(fRepairs);
	fRepairs = NULL;
	fRepairCount = fRepairCapacity = 0;
}


/*!	Finds the entry of the data stream of \a inode that \a repair refers
	to, writable in \a transaction if that is given. The entry is either in
	the inode, or in the block \a cached is set to.
*/
status_t
CheckVisitor::_StreamEntry(Transaction* transaction, Inode* inode,
	const stream_repair& repair, CachedBlock& cached, block_run** _entry)
{
	Volume* volume = GetVolume();
	BlockAllocator& allocator = volume->Allocator();
	data_stream* data = &inode->Node().data;
	int32 runsPerBlock = runs_per_block(volume->BlockSize());

	block_run array;
	int32 index = repair.index;

	switch (repair.where) {
		case kStreamDirect:
			if (index >= NUM_DIRECT_BLOCKS)
				return B_BAD_VALUE;
			*_entry = &data->direct[index];
			return B_OK;
		case kStreamIndirectArray:
			*_entry = &data->indirect;
			return B_OK;
		case kStreamDoubleArray:
			*_entry = &data->double_indirect;
			return B_OK;

		case kStreamIndirect:
			array = data->indirect;
			break;
		case kStreamDoubleArrayEntry:
			array = data->double_indirect;
			break;
		case kStreamDouble:
		{
			if (data->double_indirect.IsZero()
				|| !allocator.IsValidBlockRun(data->double_indirect)
				|| repair.index / runsPerBlock
					>= data->double_indirect.Length()) {
				return B_ENTRY_NOT_FOUND;
			}
			status_t status = cached.SetTo(
				volume->ToBlock(data->double_indirect)
					+ repair.index / runsPerBlock);
			if (status != B_OK)
				return status;
			array = ((const block_run*)cached.Block())[
				repair.index % runsPerBlock];
			index = repair.subIndex;
			break;
		}
		default:
			return B_BAD_VALUE;
	}

	if (array.IsZero() || !allocator.IsValidBlockRun(array)
		|| index / runsPerBlock >= array.Length()) {
		return B_ENTRY_NOT_FOUND;
	}

	off_t block = volume->ToBlock(array) + index / runsPerBlock;
	status_t status = transaction != NULL
		? cached.SetToWritable(*transaction, block)
		: cached.SetTo(block);
	if (status != B_OK)
		return status;

	*_entry = (block_run*)cached.WritableBlock() + index % runsPerBlock;
	return B_OK;
}


/*!	Clears the entries of the block run array \a array from \a first on. */
status_t
CheckVisitor::_ClearEntries(Transaction& transaction, block_run array,
	int32 first)
{
	Volume* volume = GetVolume();
	if (array.IsZero() || !volume->Allocator().IsValidBlockRun(array))
		return B_OK;

	int32 runsPerBlock = runs_per_block(volume->BlockSize());
	for (int32 i = first / runsPerBlock; i < array.Length(); i++) {
		CachedBlock cached(volume);
		status_t status = cached.SetToWritable(transaction,
			volume->ToBlock(array) + i);
		if (status != B_OK)
			return status;

		int32 start = i == first / runsPerBlock ? first % runsPerBlock : 0;
		memset((block_run*)cached.WritableBlock() + start, 0,
			(runsPerBlock - start) * sizeof(block_run));
	}
	return B_OK;
}


/*!	Repairs the data streams the check found broken, now that the block
	bitmap is right: first cuts off streams before their invalid runs, then
	gives nodes copies of the runs they share with others.
*/
status_t
CheckVisitor::_RepairStreams()
{
	if (fRepairCount == 0)
		return B_OK;

	int32 cut = 0;
	int32 copied = 0;
	for (int32 i = 0; i < fRepairCount; i++) {
		if (fRepairs[i].kind == kRepairCut && _CutStream(fRepairs[i]) == B_OK)
			cut++;
	}
	for (int32 i = 0; i < fRepairCount; i++) {
		if (fRepairs[i].kind == kRepairCopy
			&& _CopyRun(fRepairs[i]) == B_OK) {
			copied++;
		}
	}

	INFORM(("check: %" B_PRId32 " streams cut at an invalid block run, %"
		B_PRId32 " shared block runs copied\n", cut, copied));

	_FreeRepairs();
	return B_OK;
}


/*!	Ends the data stream of a node before its invalid block run. The runs
	after it were not marked in the check bitmap, so they are free already.
*/
status_t
CheckVisitor::_CutStream(const stream_repair& repair)
{
	Volume* volume = GetVolume();
	Vnode vnode(volume, repair.inode);
	Inode* inode;
	status_t status = vnode.Get(&inode);
	if (status != B_OK) {
		FATAL(("check: could not open node %" B_PRIdINO " to cut its "
			"stream: %s\n", repair.inode, strerror(status)));
		return status;
	}

	Transaction transaction(volume, inode->BlockNumber());
	inode->WriteLockInTransaction(transaction);

	CachedBlock cached(volume);
	block_run* entry;
	status = _StreamEntry(&transaction, inode, repair, cached, &entry);
	if (status != B_OK || *entry != repair.run) {
		FATAL(("check: node %" B_PRIdINO ": the invalid block run is gone"
			"\n", repair.inode));
		return B_ENTRY_NOT_FOUND;
	}

	data_stream* data = &inode->Node().data;
	off_t offset = repair.offset;
	int32 index = repair.index;

	switch (repair.where) {
		case kStreamDirect:
			memset(&data->direct[index], 0,
				(NUM_DIRECT_BLOCKS - index) * sizeof(block_run));
			data->max_direct_range = HOST_ENDIAN_TO_BFS_INT64(offset);
			memset(&data->indirect, 0, sizeof(block_run));
			data->max_indirect_range = 0;
			memset(&data->double_indirect, 0, sizeof(block_run));
			data->max_double_indirect_range = 0;
			break;

		case kStreamIndirectArray:
			memset(&data->indirect, 0, sizeof(block_run));
			data->max_indirect_range = 0;
			memset(&data->double_indirect, 0, sizeof(block_run));
			data->max_double_indirect_range = 0;
			break;

		case kStreamIndirect:
			cached.Unset();
			status = _ClearEntries(transaction, data->indirect, index);
			data->max_indirect_range = HOST_ENDIAN_TO_BFS_INT64(offset);
			memset(&data->double_indirect, 0, sizeof(block_run));
			data->max_double_indirect_range = 0;
			break;

		case kStreamDoubleArray:
			memset(&data->double_indirect, 0, sizeof(block_run));
			data->max_double_indirect_range = 0;
			break;

		case kStreamDoubleArrayEntry:
			cached.Unset();
			status = _ClearEntries(transaction, data->double_indirect, index);
			data->max_double_indirect_range
				= HOST_ENDIAN_TO_BFS_INT64(offset);
			break;

		case kStreamDouble:
		{
			// the rest of this array, and the arrays after it
			cached.Unset();
			int32 runsPerBlock = runs_per_block(volume->BlockSize());
			CachedBlock arrayBlock(volume);
			status = arrayBlock.SetTo(volume->ToBlock(data->double_indirect)
				+ index / runsPerBlock);
			if (status == B_OK) {
				block_run array = ((const block_run*)arrayBlock.Block())[
					index % runsPerBlock];
				arrayBlock.Unset();
				status = _ClearEntries(transaction, array, repair.subIndex);
			}
			if (status == B_OK) {
				status = _ClearEntries(transaction, data->double_indirect,
					index + 1);
			}
			data->max_double_indirect_range
				= HOST_ENDIAN_TO_BFS_INT64(offset);
			break;
		}
	}
	if (status != B_OK)
		return status;

	off_t oldSize = data->Size();
	if (oldSize > offset)
		data->size = HOST_ENDIAN_TO_BFS_INT64(offset);

	status = inode->WriteBack(transaction);
	if (status != B_OK)
		return status;
	status = transaction.Done();
	if (status != B_OK)
		return status;

	if (inode->FileCache() != NULL)
		file_cache_set_size(inode->FileCache(), data->Size());
	if (inode->Map() != NULL) {
		file_map_set_size(inode->Map(), data->Size());
		file_map_invalidate(inode->Map(), 0, oldSize);
	}

	INFORM(("check: node %" B_PRIdINO " had an invalid block run (%"
		B_PRId32 ", %u, %u): it ends at %" B_PRIdOFF " now\n", repair.inode,
		repair.run.AllocationGroup(), repair.run.Start(), repair.run.Length(),
		offset));
	return B_OK;
}


/*!	Gives a node a copy of a block run it shares with another node, and
	frees the blocks of the run only it used.
*/
status_t
CheckVisitor::_CopyRun(const stream_repair& repair)
{
	Volume* volume = GetVolume();
	BlockAllocator& allocator = volume->Allocator();
	Vnode vnode(volume, repair.inode);
	Inode* inode;
	status_t status = vnode.Get(&inode);
	if (status != B_OK) {
		FATAL(("check: could not open node %" B_PRIdINO " to copy its shared "
			"blocks: %s\n", repair.inode, strerror(status)));
		return status;
	}

	// Arrays of block runs, and the streams of directories (B+tree nodes),
	// are in the block cache; file data is not
	bool metadata = repair.where == kStreamIndirectArray
		|| repair.where == kStreamDoubleArray
		|| repair.where == kStreamDoubleArrayEntry
		|| inode->IsContainer() || inode->IsAttributeDirectory()
		|| inode->IsIndex();
	if (!metadata && inode->FileCache() != NULL)
		file_cache_sync(inode->FileCache());

	Transaction transaction(volume, inode->BlockNumber());
	inode->WriteLockInTransaction(transaction);

	CachedBlock cached(volume);
	block_run* entry;
	status = _StreamEntry(NULL, inode, repair, cached, &entry);
	if (status != B_OK || *entry != repair.run)
		return B_ENTRY_NOT_FOUND;
	cached.Unset();

	uint16 length = repair.run.Length();
	block_run copy;
	status = allocator.AllocateBlocks(transaction,
		inode->BlockRun().AllocationGroup(), 0, length, length, copy);
	if (status != B_OK) {
		FATAL(("check: no room to copy the shared block run (%" B_PRId32
			", %u, %u) of node %" B_PRIdINO ": %s\n",
			repair.run.AllocationGroup(), repair.run.Start(), length,
			repair.inode, strerror(status)));
		return status;
	}

	off_t from = volume->ToBlock(repair.run);
	off_t to = volume->ToBlock(copy);
	if (metadata) {
		for (uint16 i = 0; i < length; i++) {
			CachedBlock source(volume);
			CachedBlock target(volume);
			status = source.SetTo(from + i);
			if (status == B_OK)
				status = target.SetToWritable(transaction, to + i, true);
			if (status != B_OK)
				return status;
			memcpy(target.WritableBlock(), source.Block(),
				volume->BlockSize());
		}
	} else {
		size_t bufferSize = 64 * 1024;
		uint8* buffer = (uint8*)malloc(bufferSize);
		if (buffer == NULL)
			return B_NO_MEMORY;
		off_t size = (off_t)length << volume->BlockShift();
		off_t fromPos = from << volume->BlockShift();
		off_t toPos = to << volume->BlockShift();
		for (off_t done = 0; done < size && status == B_OK;) {
			size_t chunk = (size_t)min_c((off_t)bufferSize, size - done);
			if (read_pos(volume->Device(), fromPos + done, buffer, chunk)
					!= (ssize_t)chunk
				|| write_pos(volume->Device(), toPos + done, buffer, chunk)
					!= (ssize_t)chunk) {
				status = B_IO_ERROR;
			}
			done += chunk;
		}
		free(buffer);
		if (status != B_OK)
			return status;
		// the copy has to be on disk before the stream points to it
		ioctl(volume->Device(), B_FLUSH_DRIVE_CACHE);
	}

	status = _StreamEntry(&transaction, inode, repair, cached, &entry);
	if (status != B_OK)
		return status;
	*entry = copy;
	cached.Unset();
	status = inode->WriteBack(transaction);
	if (status != B_OK)
		return status;

	// free the blocks of the old run nobody else uses
	int32 group = repair.run.AllocationGroup();
	uint16 start = repair.run.Start();
	for (uint16 i = 0; i < length;) {
		if ((repair.own[i / 8] & (1 << (i % 8))) == 0) {
			i++;
			continue;
		}
		uint16 end = i;
		while (end < length && (repair.own[end / 8] & (1 << (end % 8))) != 0)
			end++;
		status = allocator.Free(transaction,
			block_run::Run(group, start + i, end - i));
		if (status != B_OK)
			return status;
		i = end;
	}

	status = transaction.Done();
	if (status != B_OK)
		return status;

	if (!metadata && inode->Map() != NULL)
		file_map_invalidate(inode->Map(), 0, inode->Size());

	INFORM(("check: node %" B_PRIdINO " shared the block run (%" B_PRId32
		", %u, %u): it has a copy at (%" B_PRId32 ", %u, %u) now\n",
		repair.inode, group, start, length, copy.AllocationGroup(),
		copy.Start(), copy.Length()));
	return B_OK;
}


status_t
CheckVisitor::_CheckAllocated(block_run run, const char* type)
{
	BlockAllocator& allocator = GetVolume()->Allocator();

	// make sure the block run is valid
	if (!allocator.IsValidBlockRun(run, type)) {
		Control().errors |= BFS_INVALID_BLOCK_RUN;
		return B_OK;
	}

	status_t status;

	off_t start = GetVolume()->ToBlock(run);
	off_t end = start + run.Length();

	// check if the run is allocated in the block bitmap on disk
	off_t block = start;

	while (block < end) {
		off_t firstMissing;
		status = allocator.CheckBlocks(block, end - block, true, &firstMissing);
		if (status == B_OK)
			break;
		else if (status != B_BAD_DATA)
			return status;

		off_t afterLastMissing;
		status = allocator.CheckBlocks(firstMissing, end - firstMissing, false,
			&afterLastMissing);
		if (status == B_OK)
			afterLastMissing = end;
		else if (status != B_BAD_DATA)
			return status;

		PRINT(("%s: block_run(%" B_PRId32 ", %" B_PRIu16 ", %" B_PRIu16 ")"
			": blocks %" B_PRIdOFF " - %" B_PRIdOFF " are not allocated!\n",
			type, run.AllocationGroup(), run.Start(),
			run.Length(), firstMissing, afterLastMissing - 1));

		Control().stats.missing += afterLastMissing - firstMissing;

		block = afterLastMissing;
	}

	// set bits in check bitmap, while checking if they're already set
	off_t firstSet = -1;

	for (block = start; block < end; block++) {
		if (_CheckBitmapIsUsedAt(block)) {
			if (firstSet == -1) {
				firstSet = block;
				Control().errors |= BFS_BLOCKS_ALREADY_SET;
			}
			Control().stats.already_set++;
		} else {
			if (firstSet != -1) {
				FATAL(("%s: block_run(%d, %u, %u): blocks %" B_PRIdOFF
					" - %" B_PRIdOFF " are already set!\n", type,
					(int)run.AllocationGroup(), run.Start(), run.Length(),
					firstSet, block - 1));
				firstSet = -1;
			}
			_SetCheckBitmapAt(block);
		}
	}

	return B_OK;
}


status_t
CheckVisitor::_PrepareIndices()
{
	int32 count = 0;

	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		Vnode vnode(GetVolume(), index->run);
		Inode* inode;
		status_t status = vnode.Get(&inode);
		if (status != B_OK) {
			FATAL(("check: Could not open index at %" B_PRIdOFF "\n",
				GetVolume()->ToBlock(index->run)));
			return status;
		}

		BPlusTree* tree = inode->Tree();
		if (tree == NULL) {
			// TODO: We can't yet repair those
			continue;
		}

		status = tree->MakeEmpty();
		if (status != B_OK)
			return status;

		index->inode = inode;
		vnode.Keep();
		count++;
	}

	return count == 0 ? B_ENTRY_NOT_FOUND : B_OK;
}


void
CheckVisitor::_FreeIndices()
{
	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		if (index->inode != NULL) {
			put_vnode(GetVolume()->FSVolume(),
				GetVolume()->ToVnode(index->inode->BlockRun()));
		}
		delete index;
	}
	Indices().MakeEmpty();
}


status_t
CheckVisitor::_AddInodeToIndex(Inode* inode)
{
	Transaction transaction(GetVolume(), inode->BlockNumber());

	for (int32 i = 0; i < Indices().CountItems(); i++) {
		check_index* index = Indices().Array()[i];
		if (index->inode == NULL)
			continue;

		index->inode->WriteLockInTransaction(transaction);

		BPlusTree* tree = index->inode->Tree();
		if (tree == NULL)
			return B_ERROR;

		status_t status = B_OK;

		if (!strcmp(index->name, "name")) {
			if (inode->InNameIndex()) {
				char name[B_FILE_NAME_LENGTH];
				if (inode->GetName(name, B_FILE_NAME_LENGTH) != B_OK)
					return B_ERROR;

				status = tree->Insert(transaction, name, inode->ID());
			}
		} else if (!strcmp(index->name, "last_modified")) {
			if (inode->InLastModifiedIndex()) {
				status = tree->Insert(transaction, inode->OldLastModified(),
					inode->ID());
			}
		} else if (!strcmp(index->name, "size")) {
			if (inode->InSizeIndex())
				status = tree->Insert(transaction, inode->Size(), inode->ID());
		} else {
			uint8 key[MAX_INDEX_KEY_LENGTH];
			size_t keyLength = sizeof(key);
			if (inode->ReadAttribute(index->name, B_ANY_TYPE, 0, key,
					&keyLength) == B_OK) {
				status = tree->Insert(transaction, key, keyLength, inode->ID());
				if (status == B_BAD_VALUE) {
					// Too short for this index (see
					// BPlusTree::_IsValidKeyLength()): not indexed
					status = B_OK;
				}
			}
		}

		if (status != B_OK)
			return status;
	}

	return transaction.Done();
}

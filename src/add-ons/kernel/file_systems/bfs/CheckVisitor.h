/*
 * Copyright 2002-2012, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2012, Andreas Henriksson, sausageboy@gmail.com
 * This file may be used under the terms of the MIT License.
 */
#ifndef CHECK_VISITOR_H
#define CHECK_VISITOR_H


#include "system_dependencies.h"


#include "bfs_control.h"
#include "FileSystemVisitor.h"


class Vnode;


class BlockAllocator;
class BPlusTree;
struct check_index;

typedef Stack<check_index*> IndexStack;


class CheckVisitor : public FileSystemVisitor {
public:
								CheckVisitor(Volume* volume);
	virtual						~CheckVisitor();

			check_control&		Control() { return control; }
			IndexStack&			Indices() { return indices; }
			uint32				Pass() { return control.pass; }

			status_t			StartBitmapPass();
			status_t			WriteBackCheckBitmap();
			status_t			StartIndexPass();
			status_t			StopChecking();

			void				BlocksChanged(off_t block, uint32 length);

	virtual status_t			VisitDirectoryEntry(Inode* inode,
									Inode* parent, const char* treeName);
	virtual bool				ShouldVisitAttributes(Inode* inode);
	virtual status_t			VisitInode(Inode* inode, const char* treeName);

	virtual status_t			OpenInodeFailed(status_t reason, ino_t id,
									Inode* parent, char* treeName,
									TreeIterator* iterator);
	virtual status_t			OpenBPlusTreeFailed(Inode* inode);
	virtual status_t			TreeIterationFailed(status_t reason,
									Inode* parent);

private:
			status_t			_RemoveInvalidNode(Inode* parent,
									BPlusTree* tree, Inode* inode,
									const char* name);

			bool				_IsStaleEntry(Inode* inode,
									const char* localName);

			bool				_ControlValid();
			bool				_CheckBitmapIsUsedAt(off_t block) const;
			void				_SetCheckBitmapAt(off_t block);
			status_t			_CheckInodeBlocks(Inode* inode,
									const char* name);
			status_t			_CheckAllocated(block_run run,
									const char* type);

			size_t				_BitmapSize() const;

			status_t			_FindOrphans(ino_t** _orphans, int32* _count);
			status_t			_RecoverOrphans();
			status_t			_RestoreOrphan(ino_t id, ino_t directoryID);
			status_t			_OpenOrphan(ino_t id, Vnode& vnode,
									Inode** _inode);
			status_t			_ResetTree(ino_t id);
			status_t			_WriteEmptyTree(Inode* raw, int32 nodeSize);
			status_t			_LinkOrphan(Inode* directory, Inode* inode,
									const char* name, bool rename);
			status_t			_GetLostAndFound(Vnode& vnode,
									Inode** _directory);

			status_t			_PrepareIndices();
			void				_FreeIndices();
			status_t			_AddInodeToIndex(Inode* inode);

private:
			check_control		control;
			IndexStack			indices;

			uint32*				fCheckBitmap;
			uint32*				fChangedBitmap;
			ino_t				fSkipInode;
			int32				fRecoveredOrphans;
};


#endif	// CHECK_VISITOR_H

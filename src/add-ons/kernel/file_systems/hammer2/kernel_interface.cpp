// SPDX-License-Identifier: MIT
#include <algorithm>
#include "Volume.h"

#ifndef FS_SHELL
#	include <dirent.h>
#	include <file_cache.h>
#	include <fs_cache.h>
#	include <fs_info.h>
#	include <fs_interface.h>
#	include <fs_volume.h>
#	include <KernelExport.h>
#	include <lock.h>
#	include <NodeMonitor.h>
#	include <sys/stat.h>
#endif
#include <file_systems/QueryParser.h>


using namespace Hammer2;

namespace {

const uint32 kOperations = B_DISK_SYSTEM_SUPPORTS_INITIALIZING
	| B_DISK_SYSTEM_SUPPORTS_CONTENT_NAME | B_DISK_SYSTEM_SUPPORTS_WRITING;

extern fs_volume_ops sVolumeOps;
extern fs_vnode_ops sNodeOps;


struct QueryCookie;
static void LiveChange(fs_volume*, Node&, const char*, int);
static void LiveEntry(fs_volume*, Node&, Key, const char*, Key = 0, const char* = NULL);


// Query cursors hold immutable references. The shared leaf cache is
// bounded independently of the number of queries and of volume size.
struct CachedPage {
	Ref ref;
	size_t length;
	uint32 type;
	uint8 data[kBlock];
};


#ifndef FS_SHELL
struct Waiter {
	Waiter* next;
	sem_id done;
	bool fileOnly;
	status_t result;
};
#endif


struct Mount : Volume {
	Mount(int device, Key bytes) : Volume(device, bytes), indices(NULL), queries(NULL)
	{
		memset(pages, 0, sizeof(pages));
		replace = 0;
#ifndef FS_SHELL
		wake = -1;
		worker = -1;
		waiters = NULL;
		stopping = false;
		failure = B_OK;
#endif
		recursive_lock_init(&lock, "hammer2 volume");
		recursive_lock_init(&ioLock, "hammer2 cache I/O");
	}

	~Mount()
	{
#ifndef FS_SHELL
		if (worker >= 0) {
			recursive_lock_lock(&lock);
			stopping = true;
			recursive_lock_unlock(&lock);
			release_sem(wake);
			wait_for_thread(worker, NULL);
		}
		if (wake >= 0)
			delete_sem(wake);
#endif
		for (size_t i = 0; i < 16; i++)
			delete pages[i];
		recursive_lock_destroy(&ioLock);
		recursive_lock_destroy(&lock);
		close(fd);
	}

#ifndef FS_SHELL
	sem_id wake;
	thread_id worker;
	Waiter* waiters;
	bool stopping;
	status_t failure;
#endif
	CachedPage* pages[16];
	unsigned replace;
	Node* indices;
	QueryCookie* queries;
	recursive_lock lock;
	recursive_lock ioLock;
};


// Cache I/O may fault or wait for a page writer. Page callbacks take only
// the metadata lock and must be able to run while a cache call is waiting.
struct IOLocked {
	explicit IOLocked(fs_volume* fs) : volume(*(Mount*)fs->private_volume)
	{
		recursive_lock_lock(&volume.ioLock);
	}

	~IOLocked() { recursive_lock_unlock(&volume.ioLock); }

	Mount& volume;
};


struct Locked {
	explicit Locked(fs_volume* fs) : volume(*(Mount*)fs->private_volume)
	{
		recursive_lock_lock(&volume.lock);
	}

	~Locked() { recursive_lock_unlock(&volume.lock); }

	Mount& volume;
};


static Node&
Private(fs_vnode* vnode)
{
	return *(Node*)vnode->private_node;
}


static uint32
UnixID(const hammer2_uuid& uuid)
{
	uint32 id;
	memcpy(&id, uuid.bytes + 12, sizeof(id));
	return id;
}


static void
SetID(hammer2_uuid& uuid, uint32 id)
{
	memset(&uuid, 0, sizeof(uuid));
	memcpy(uuid.bytes + 12, &id, sizeof(id));
}


static mode_t
Mode(const Node& node)
{
	mode_t mode = node.inode.meta.mode & 07777;
	switch (node.inode.meta.type) {
		case HAMMER2_OBJTYPE_DIRECTORY: return mode | S_IFDIR;
		case HAMMER2_OBJTYPE_REGFILE: return mode | S_IFREG;
		case HAMMER2_OBJTYPE_SOFTLINK: return mode | S_IFLNK;
		default: return 0;
	}
}


static status_t
Access(fs_volume* fs, fs_vnode* vnode, int mode)
{
	Locked guard(fs);
	if (guard.volume.readOnly && (mode & W_OK))
		return B_READ_ONLY_DEVICE;
	Node& node = Private(vnode);
	return check_access_permissions(mode, Mode(node), UnixID(node.inode.meta.gid),
		UnixID(node.inode.meta.uid));
}


static status_t
GetNode(fs_volume* fs, ino_t id, fs_vnode* vnode, int* type, uint32* flags, bool)
{
	Locked guard(fs);
	Node* node;
	status_t result = guard.volume.GetNode(id, node);
	if (result != B_OK)
		return result;
	if (node->inode.meta.reservedD8 >= kAttributes
		&& node->inode.meta.reservedD8 <= kIndex)
		return B_ENTRY_NOT_FOUND;
	if (!Mode(*node))
		return B_NOT_SUPPORTED;
	if (S_ISREG(Mode(*node))) {
		node->cache = file_cache_create(fs->id, id, node->inode.meta.size);
		if (!node->cache)
			return B_NO_MEMORY;
	}
	node->pins++;
	vnode->private_node = node;
	vnode->ops = &sNodeOps;
	*type = Mode(*node);
	*flags = 0;
	return B_OK;
}


static status_t
PutNode(fs_volume* fs, fs_vnode* vnode, bool)
{
	Node& node = Private(vnode);
	if (node.cache)
		file_cache_delete(node.cache);
	Locked guard(fs);
	node.cache = NULL;
	if (node.pins)
		node.pins--;
	if (!node.pins && !node.inode.meta.nlinks)
		guard.volume.dirty = true;
	return B_OK;
}


static status_t
Lookup(fs_volume* fs, fs_vnode* vnode, const char* name, ino_t* id)
{
	Locked guard(fs);
	Node& dir = Private(vnode);
	if (!S_ISDIR(Mode(dir)))
		return B_NOT_A_DIRECTORY;
	status_t result = Access(fs, vnode, X_OK);
	if (result != B_OK)
		return result;
	if (!strcmp(name, "."))
		*id = dir.inode.meta.inum;
	else if (!strcmp(name, ".."))
		*id = &dir == &guard.volume.root ? 1 : dir.inode.meta.iparent;
	else {
		size_t index;
		result = guard.volume.Lookup(dir, name, index);
		if (result != B_OK)
			return result;
		*id = dir.refs.items[index].embed.dirent.inum;
	}
	return get_vnode(fs, *id, NULL);
}


static void
SetTime(struct timespec& value, Key usecs)
{
	value.tv_sec = usecs / 1000000;
	value.tv_nsec = (usecs % 1000000) * 1000;
}


static Key
Usecs(const struct timespec& value)
{
	return Key(value.tv_sec) * 1000000 + value.tv_nsec / 1000;
}


static status_t
ReadStat(fs_volume* fs, fs_vnode* vnode, struct stat* st)
{
	Locked guard(fs);
	Node& node = Private(vnode);
	const hammer2_inode_meta& m = node.inode.meta;
	memset(st, 0, sizeof(*st));
	st->st_dev = fs->id;
	st->st_ino = m.inum;
	st->st_mode = Mode(node);
	st->st_size = m.size;
	st->st_nlink = m.nlinks;
	st->st_blksize = kBlock;
	st->st_blocks = (m.size + 511) / 512;
	st->st_uid = UnixID(m.uid);
	st->st_gid = UnixID(m.gid);
	SetTime(st->st_atim, m.atime ? m.atime : m.mtime);
	SetTime(st->st_mtim, m.mtime);
	SetTime(st->st_ctim, m.ctime);
	SetTime(st->st_crtim, m.btime);
	return B_OK;
}


static status_t
ChangeSize(fs_volume* fs, Node& node, off_t newSize)
{
	if (newSize < 0 || !node.cache)
		return B_BAD_VALUE;
	off_t oldSize;
	{
		Locked guard(fs);
		oldSize = node.inode.meta.size;
		status_t status = guard.volume.Resize(node, newSize);
		if (status != B_OK)
			return status;
	}
#ifdef FS_SHELL
	(void)oldSize;
	return file_cache_set_size(node.cache, newSize);
#else
	// The writer may already hold a batch of pages from the old file.
	// Wait without the volume lock before those offsets can be reused.
	status_t status = file_cache_set_size_wait(node.cache, newSize);
	// A partially cached last page can still contain bytes from before a
	// truncate. Full sparse pages are supplied by ReadPages as zeroes.
	if (status == B_OK && oldSize < newSize && oldSize % B_PAGE_SIZE) {
		size_t tail = B_PAGE_SIZE - oldSize % B_PAGE_SIZE;
		if (newSize - oldSize < (off_t)tail)
			tail = newSize - oldSize;
		status = file_cache_write(node.cache, NULL, oldSize, NULL, &tail);
	}
	return status;
#endif
}


static status_t
WriteStat(fs_volume* fs, fs_vnode* vnode, const struct stat* st, uint32 mask)
{
	IOLocked io(fs);
	Node& node = Private(vnode);
	hammer2_inode_meta& m = node.inode.meta;
	{
		Locked guard(fs);
		if (guard.volume.readOnly)
			return B_READ_ONLY_DEVICE;
		status_t result = check_write_stat_permissions(UnixID(m.gid), UnixID(m.uid),
			Mode(node), mask, st);
		if (result != B_OK)
			return result;
	}
	if (mask & B_STAT_SIZE) {
		status_t result = ChangeSize(fs, node, st->st_size);
		if (result != B_OK)
			return result;
	}
	Locked guard(fs);
	if (mask & B_STAT_MODE)
		m.mode = st->st_mode & 07777;
	if (mask & B_STAT_UID)
		SetID(m.uid, st->st_uid);
	if (mask & B_STAT_GID)
		SetID(m.gid, st->st_gid);
	if (mask & B_STAT_ACCESS_TIME)
		m.atime = Usecs(st->st_atim);
	if (mask & B_STAT_MODIFICATION_TIME)
		m.mtime = Usecs(st->st_mtim);
	if (mask & B_STAT_CREATION_TIME)
		m.btime = Usecs(st->st_crtim);
	m.ctime = Now();
	node.dirty = guard.volume.dirty = true;
	LiveChange(fs, node, NULL, 0);
	notify_stat_changed(fs->id, m.iparent, m.inum, mask);
	return B_OK;
}


static status_t
Open(fs_volume* fs, fs_vnode* vnode, int flags, void** cookie)
{
	IOLocked io(fs);
	int mode = (flags & O_RWMASK) == O_RDONLY ? R_OK : W_OK;
	if ((flags & O_RWMASK) == O_RDWR)
		mode |= R_OK;
	if (flags & O_TRUNC)
		mode |= W_OK;
	if ((mode & W_OK) && S_ISDIR(Mode(Private(vnode))))
		return B_IS_A_DIRECTORY;
	status_t status = Access(fs, vnode, mode);
	if (status == B_OK && (flags & O_TRUNC))
		status = ChangeSize(fs, Private(vnode), 0);
	*cookie = (void*)(addr_t)flags;
	return status;
}


static status_t
Close(fs_volume*, fs_vnode*, void*)
{
	return B_OK;
}


static status_t
CreateEntry(fs_volume* fs, fs_vnode* vnode, const char* name, int type,
	int perms, const char* path, ino_t* id)
{
	Locked guard(fs);
	Volume& volume = guard.volume;
	Node& dir = Private(vnode);
	if (!S_ISDIR(Mode(dir)))
		return B_NOT_A_DIRECTORY;
	status_t status = Access(fs, vnode, W_OK | X_OK);
	if (status != B_OK)
		return status;
	Node* node;
	status = volume.Create(dir, name, type, perms, node);
	if (status != B_OK)
		return status;
	hammer2_inode_meta& m = node->inode.meta;
	SetID(m.uid, geteuid());
	SetID(m.gid, getegid());
	if (path) {
		size_t length = strlen(path);
		status = volume.Write(*node, 0, path, length);
	}
	if (status == B_OK && id) {
		*id = m.inum;
		status = new_vnode(fs, *id, node, &sNodeOps);
		if (status == B_OK) {
			node->pins++;
			node->cache = file_cache_create(fs->id, *id, 0);
			status = node->cache
				? publish_vnode(fs, *id, node, &sNodeOps, Mode(*node), 0)
				: B_NO_MEMORY;
			if (status != B_OK) {
				file_cache_delete(node->cache);
				node->cache = NULL;
				remove_vnode(fs, *id);
				put_vnode(fs, *id);
			}
		}
	}
	if (status != B_OK) {
		size_t i;
		if (volume.Lookup(dir, name, i) == B_OK)
			dir.refs.Remove(i);
		m.nlinks = 0;
		return status;
	}
	LiveEntry(fs, *node, dir.inode.meta.inum, name);
	notify_entry_created(fs->id, dir.inode.meta.inum, name, m.inum);
	return B_OK;
}


static status_t
Create(fs_volume* fs, fs_vnode* dir, const char* name, int flags, int perms,
	void** cookie, ino_t* id)
{
	IOLocked io(fs);
	status_t status = CreateEntry(fs, dir, name, HAMMER2_OBJTYPE_REGFILE,
		perms, NULL, id);
	if (status == B_FILE_EXISTS && !(flags & O_EXCL)) {
		status = Lookup(fs, dir, name, id);
		if (status != B_OK)
			return status;
		Node* node;
		{
			Locked guard(fs);
			status = guard.volume.GetNode(*id, node);
		}
		if (status == B_OK) {
			fs_vnode existing = {node, &sNodeOps};
			status = Open(fs, &existing, flags, cookie);
		}
		if (status != B_OK)
			put_vnode(fs, *id);
		return status;
	}
	*cookie = (void*)(addr_t)flags;
	return status;
}


static status_t
MakeDir(fs_volume* fs, fs_vnode* parent, const char* name, int perms)
{
	return CreateEntry(fs, parent, name, HAMMER2_OBJTYPE_DIRECTORY, perms, NULL, NULL);
}


static status_t
MakeSymlink(fs_volume* fs, fs_vnode* parent, const char* name,
	const char* path, int mode)
{
	return CreateEntry(fs, parent, name, HAMMER2_OBJTYPE_SOFTLINK, mode, path, NULL);
}


static status_t
ReadLink(fs_volume* fs, fs_vnode* vnode, char* buffer, size_t* length)
{
	Locked guard(fs);
	Node& node = Private(vnode);
	if (!S_ISLNK(Mode(node)))
		return B_BAD_VALUE;
	status_t status = guard.volume.Read(node, 0, buffer, *length);
	if (status == B_OK)
		*length = node.inode.meta.size;
	return status;
}


static bool
CanPage(fs_volume*, fs_vnode* vnode, void*)
{
	return Private(vnode).cache != NULL;
}


static status_t
Pages(fs_volume* fs, fs_vnode* vnode, off_t pos, const iovec* vecs,
	size_t count, size_t* bytes, bool writing)
{
	Locked guard(fs);
	Node& node = Private(vnode);
	size_t left = *bytes;
	*bytes = 0;
	if (pos < 0 || !node.cache)
		return B_BAD_VALUE;
	Key available = Key(pos) < node.inode.meta.size ? node.inode.meta.size - pos : 0;
	size_t discarded = 0;
	if (left > available) {
		// A queued page-out can span a concurrent truncate. Its suffix
		// has been discarded by Resize. Retrying it as a short write
		// would put the retired pages back on the dirty queue.
		if (writing)
			discarded = left - available;
		left = available;
	}
	for (size_t i = 0; i < count && left; i++) {
		size_t n = vecs[i].iov_len < left ? vecs[i].iov_len : left;
		status_t status = writing
			? guard.volume.Write(node, pos, vecs[i].iov_base, n)
			: guard.volume.Read(node, pos, vecs[i].iov_base, n);
		*bytes += n;
		if (status != B_OK)
			return status;
		pos += n;
		left -= n;
	}
	if (!left)
		*bytes += discarded;
	return B_OK;
}


static status_t
ReadPages(fs_volume* fs, fs_vnode* node, void*, off_t pos, const iovec* vecs,
	size_t count, size_t* bytes)
{
	return Pages(fs, node, pos, vecs, count, bytes, false);
}


static status_t
WritePages(fs_volume* fs, fs_vnode* node, void*, off_t pos, const iovec* vecs,
	size_t count, size_t* bytes)
{
	return Pages(fs, node, pos, vecs, count, bytes, true);
}


static status_t
Read(fs_volume* fs, fs_vnode* vnode, void* cookie, off_t pos, void* data,
	size_t* size)
{
	IOLocked io(fs);
	Node& node = Private(vnode);
	if (!node.cache || pos < 0)
		return B_BAD_VALUE;
	return file_cache_read(node.cache, cookie, pos, data, size);
}


static status_t
Write(fs_volume* fs, fs_vnode* vnode, void* cookie, off_t pos, const void* data,
	size_t* size)
{
	IOLocked io(fs);
	Node& node = Private(vnode);
	off_t oldSize;
	{
		Locked guard(fs);
		if (guard.volume.readOnly)
			return B_READ_ONLY_DEVICE;
		oldSize = node.inode.meta.size;
		if ((addr_t)cookie & O_APPEND)
			pos = oldSize;
		if (!node.cache || pos < 0 || *size > Key(INT64_MAX - pos))
			return B_BAD_VALUE;
	}
	if (!*size)
		return B_OK;
	if (pos + (off_t)*size > oldSize) {
		status_t result = ChangeSize(fs, node, pos + *size);
		if (result != B_OK)
			return result;
	}
	status_t status = file_cache_write(node.cache, cookie, pos, data, size);
	if (status != B_OK && pos + (off_t)*size > oldSize)
		ChangeSize(fs, node, oldSize);
	if (status == B_OK) {
		Locked guard(fs);
		node.Changed();
		guard.volume.dirty = true;
		LiveChange(fs, node, NULL, 0);
		notify_stat_changed(fs->id, node.inode.meta.iparent, node.inode.meta.inum,
			B_STAT_SIZE | B_STAT_MODIFICATION_TIME);
	}
	return status;
}


static status_t
OpenDir(fs_volume* fs, fs_vnode* dir, void** cookie)
{
	if (!S_ISDIR(Mode(Private(dir))))
		return B_NOT_A_DIRECTORY;
	status_t status = Access(fs, dir, R_OK);
	if (status != B_OK)
		return status;
	*cookie = new(std::nothrow) Key(0);
	return *cookie ? B_OK : B_NO_MEMORY;
}


static status_t
FreeDir(fs_volume*, fs_vnode*, void* cookie)
{
	delete (Key*)cookie;
	return B_OK;
}


static status_t
RewindDir(fs_volume*, fs_vnode*, void* cookie)
{
	*(Key*)cookie = 0;
	return B_OK;
}


static status_t
ReadDir(fs_volume* fs, fs_vnode* dir, void* cookie, struct dirent* entry,
	size_t size, uint32* count)
{
	if (!*count)
		return B_OK;
	*count = 0;
	Locked guard(fs);
	Node& node = Private(dir);
	Key& cursor = *(Key*)cookie;
	Key next = cursor + 1;
	char name[256];
	if (cursor == 0 || cursor == 1) {
		strcpy(name, cursor ? ".." : ".");
		entry->d_ino = cursor && &node != &guard.volume.root
			? node.inode.meta.iparent : node.inode.meta.inum;
	} else {
		size_t i = node.refs.Find(cursor | HAMMER2_DIRHASH_VISIBLE);
		if (i == node.refs.count || cursor == ~Key(0))
			return B_OK;
		const Ref& ref = node.refs.items[i];
		status_t status = guard.volume.EntryName(ref, name, node.IsMetadataDir());
		if (status != B_OK)
			return status;
		entry->d_ino = ref.embed.dirent.inum;
		next = ref.key == ~Key(0) ? ref.key : ref.key + 1;
	}
	size_t bytes = offsetof(struct dirent, d_name) + strlen(name) + 1;
	if (bytes > size)
		return B_BUFFER_OVERFLOW;
	entry->d_dev = fs->id;
	entry->d_reclen = bytes;
	strcpy(entry->d_name, name);
	cursor = next;
	*count = 1;
	return B_OK;
}


#include "Attributes.inc"
#include "Indices.inc"
#include "Queries.inc"


static status_t
Link(fs_volume* fs, fs_vnode* parent, const char* name, fs_vnode* target)
{
	Locked guard(fs);
	Node& dir = Private(parent);
	Node& node = Private(target);
	if (S_ISDIR(Mode(node)))
		return B_NOT_ALLOWED;
	status_t status = Access(fs, parent, W_OK | X_OK);
	if (status == B_OK)
		status = guard.volume.Link(dir, name, node);
	if (status == B_OK)
		LiveEntry(fs, node, dir.inode.meta.inum, name);
	if (status == B_OK)
		notify_entry_created(fs->id, dir.inode.meta.inum, name, node.inode.meta.inum);
	return status;
}


// remove_vnode() only marks an existing vnode. Bring an idle vnode off
// the VFS unused list so the final put destroys it. Neither operation may
// wait for page I/O while holding the volume lock.
struct RemovedVnode {
	explicit RemovedVnode(fs_volume* volume) : fs(volume), id(0) {}
	~RemovedVnode()
	{
		if (id && get_vnode(fs, id, NULL) == B_OK) {
			remove_vnode(fs, id);
			put_vnode(fs, id);
		}
	}

	fs_volume* fs;
	Key id;
};


static status_t
Remove(fs_volume* fs, fs_vnode* vnode, const char* name, bool directory)
{
	RemovedVnode removed(fs);
	Locked guard(fs);
	Node& dir = Private(vnode);
	status_t status = Access(fs, vnode, W_OK | X_OK);
	if (status != B_OK)
		return status;
	size_t index;
	status = guard.volume.Lookup(dir, name, index);
	if (status != B_OK)
		return status;
	Key id = dir.refs.items[index].embed.dirent.inum;
	Node* node;
	status = guard.volume.GetNode(id, node);
	if (status != B_OK)
		return status;
	if (directory != bool(S_ISDIR(Mode(*node))))
		return directory ? B_NOT_A_DIRECTORY : B_IS_A_DIRECTORY;
	if (directory && node->refs.count)
		return B_DIRECTORY_NOT_EMPTY;
	if (node->inode.meta.nlinks == 0)
		return B_BAD_DATA;
	if (node->inode.meta.nlinks == 1) {
		status = guard.volume.DropAttributes(*node);
		if (status != B_OK)
			return status;
	}
	dir.refs.Remove(index);
	dir.Changed();
	node->dirty = guard.volume.dirty = true;
	if (--node->inode.meta.nlinks == 0)
		removed.id = id;
	LiveEntry(fs, *node, 0, NULL, dir.inode.meta.inum, name);
	notify_entry_removed(fs->id, dir.inode.meta.inum, name, id);
	return B_OK;
}


static status_t
Unlink(fs_volume* fs, fs_vnode* dir, const char* name)
{
	return Remove(fs, dir, name, false);
}


static status_t
RemoveDir(fs_volume* fs, fs_vnode* dir, const char* name)
{
	return Remove(fs, dir, name, true);
}


static status_t
Rename(fs_volume* fs, fs_vnode* from, const char* name, fs_vnode* to,
	const char* newName)
{
	RemovedVnode removed(fs);
	Locked guard(fs);
	Volume& volume = guard.volume;
	Node& source = Private(from);
	Node& target = Private(to);
	status_t result = Access(fs, from, W_OK | X_OK);
	if (result == B_OK)
		result = Access(fs, to, W_OK | X_OK);
	if (result != B_OK)
		return result;
	size_t i;
	result = volume.Lookup(source, name, i);
	if (result != B_OK)
		return result;
	Key sourceKey = source.refs.items[i].key;
	Key id = source.refs.items[i].embed.dirent.inum;
	Node* node;
	result = volume.GetNode(id, node);
	if (result != B_OK)
		return result;
	if (S_ISDIR(Mode(*node))) {
		Node* ancestor = &target;
		for (size_t depth = 0; ancestor != &volume.root; depth++) {
			if (ancestor == node || depth > 4096)
				return B_BAD_VALUE;
			result = volume.GetNode(ancestor->inode.meta.iparent, ancestor);
			if (result != B_OK)
				return result;
		}
	}
	Node* replaced = NULL;
	Ref old = {};
	result = volume.Lookup(target, newName, i);
	if (result == B_OK) {
		old = target.refs.items[i];
		if (old.embed.dirent.inum == id)
			return B_OK;
		result = volume.GetNode(old.embed.dirent.inum, replaced);
		if (result != B_OK)
			return result;
		if (bool(S_ISDIR(Mode(*node))) != bool(S_ISDIR(Mode(*replaced))))
			return S_ISDIR(Mode(*node)) ? B_NOT_A_DIRECTORY : B_IS_A_DIRECTORY;
		if (S_ISDIR(Mode(*replaced)) && replaced->refs.count)
			return B_DIRECTORY_NOT_EMPTY;
		target.refs.Remove(i);
	} else if (result != B_ENTRY_NOT_FOUND)
		return result;
	result = volume.Link(target, newName, *node);
	if (result != B_OK) {
		if (replaced)
			target.refs.Insert(old);
		return result;
	}
	if (replaced && replaced->inode.meta.nlinks == 1) {
		result = volume.DropAttributes(*replaced);
		if (result != B_OK) {
			size_t added;
			if (volume.Lookup(target, newName, added) == B_OK)
				target.refs.Remove(added);
			node->inode.meta.nlinks--;
			target.refs.Insert(old);
			return result;
		}
	}
	source.refs.Remove(source.refs.Find(sourceKey));
	source.Changed();
	node->inode.meta.nlinks--;
	node->inode.meta.iparent = target.inode.meta.inum;
	node->inode.meta.name_len = strlen(newName);
	memcpy(node->inode.filename, newName, node->inode.meta.name_len);
	node->inode.meta.name_key = NameKey(newName);
	if (replaced) {
		replaced->dirty = true;
		if (--replaced->inode.meta.nlinks == 0)
			removed.id = replaced->inode.meta.inum;
		LiveEntry(fs, *replaced, 0, NULL, target.inode.meta.inum, newName);
		notify_entry_removed(fs->id, target.inode.meta.inum, newName,
			replaced->inode.meta.inum);
	}
	LiveEntry(fs, *node, target.inode.meta.inum, newName, source.inode.meta.inum, name);
	notify_entry_moved(fs->id, source.inode.meta.inum, name,
		target.inode.meta.inum, newName, id);
	return B_OK;
}


static status_t
Commit(Mount& volume, bool fileOnly, SealedWrite* batch = NULL)
{
	Key start = Now();
	status_t status = UpdateIndices(volume);
	volume.stats.indexTime += Now() - start;
	if (status != B_OK)
		return status;
	if (volume.indices && (volume.dirty || (volume.pending && !fileOnly)))
		volume.root.inode.meta.reservedE8[2] = volume.header.modify_tid + 1;
	return volume.Sync(fileOnly, batch);
}


#ifndef FS_SHELL
static int32
Flusher(void* data)
{
	Mount& volume = *(Mount*)data;
	for (;;) {
		acquire_sem_etc(volume.wake, 1, B_RELATIVE_TIMEOUT, 500000);
		recursive_lock_lock(&volume.lock);
		if (volume.stopping) {
			recursive_lock_unlock(&volume.lock);
			return B_OK;
		}
		Waiter* list = volume.waiters;
		volume.waiters = NULL;
		status_t result = volume.failure;
		bool fileOnly = list != NULL;
		for (Waiter* waiter = list; waiter && fileOnly; waiter = waiter->next)
			fileOnly = waiter->fileOnly;
		if (result == B_OK && (volume.dirty || volume.pending)) {
			SealedWrite batch;
			result = Commit(volume, fileOnly, &batch);
			if (result == B_OK && volume.Writing()) {
				// Readers still see the immutable write via ReadBlock. New
				// writers can fill the next group while the device flushes.
				recursive_lock_unlock(&volume.lock);
				result = batch.Submit(volume.fd);
				recursive_lock_lock(&volume.lock);
				volume.CompleteWrite();
			}
			// A failed publication barrier leaves the durable slot unknown.
			if (result == B_IO_ERROR) {
				volume.failure = result;
				volume.readOnly = true;
			}
		}
		recursive_lock_unlock(&volume.lock);
		while (list) {
			Waiter* next = list->next;
			list->result = result;
			release_sem(list->done);
			list = next;
		}
	}
}
#endif


static status_t
Flush(fs_volume* fs, bool fileOnly)
{
#ifdef FS_SHELL
	Locked guard(fs);
	return Commit(guard.volume, false);
#else
	Waiter waiter;
	{
		Locked guard(fs);
		Mount& volume = guard.volume;
		if (volume.readOnly || (!volume.Writing() && !volume.dirty
			&& (!volume.pending || fileOnly)))
			return volume.failure;
		waiter.done = create_sem(0, "hammer2 commit");
		if (waiter.done < 0)
			return waiter.done;
		waiter.fileOnly = fileOnly;
		waiter.next = volume.waiters;
		volume.waiters = &waiter;
		volume.stats.requests++;
		if (!waiter.next)
			release_sem(volume.wake);
	}
	// This stack entry must remain live through completion of both barriers.
	while (acquire_sem(waiter.done) == B_INTERRUPTED) {
	}
	delete_sem(waiter.done);
	return waiter.result;
#endif
}


static status_t
Ioctl(fs_volume* fs, fs_vnode*, void*, uint32 op, void* buffer, size_t length)
{
	if (op != 'H2st' || length != sizeof(Counters))
		return B_DEV_INVALID_IOCTL;
	Counters result;
	{
		Locked guard(fs);
		Mount& volume = guard.volume;
		result = volume.stats;
		result.cacheBytes = volume.CacheSize() + sizeof(Mount) - sizeof(Volume);
		for (size_t i = 0; i < 16; i++) {
			if (volume.pages[i])
				result.cacheBytes += sizeof(CachedPage);
		}
		for (Node* node = &volume.root; node; node = node->next)
			result.nodes++;
	}
	return user_memcpy(buffer, &result, sizeof(result));
}


static status_t
FileSync(fs_volume* fs, fs_vnode* vnode, bool)
{
	void* cache = Private(vnode).cache;
	if (cache) {
		status_t status = file_cache_sync(cache);
		if (status != B_OK)
			return status;
	}
	return Flush(fs, true);
}


static status_t
Sync(fs_volume* fs)
{
	return Flush(fs, false);
}


static status_t
Unmount(fs_volume* fs)
{
	status_t result = Sync(fs);
	put_vnode(fs, 1);
	delete (Mount*)fs->private_volume;
	return result;
}


static status_t
Info(fs_volume* fs, struct fs_info* info)
{
	Locked guard(fs);
	Volume& volume = guard.volume;
	info->flags = B_FS_IS_PERSISTENT | B_FS_HAS_ATTR | B_FS_HAS_MIME
		| B_FS_SUPPORTS_NODE_MONITORING
		| (guard.volume.indices ? B_FS_HAS_QUERY : 0)
		| (volume.readOnly ? B_FS_IS_READONLY : 0);
	info->block_size = kUnit;
	info->io_size = kBlock;
	info->total_blocks = volume.size / kUnit;
	info->free_blocks = volume.header.allocator_free / kUnit;
	strlcpy(info->volume_name, (const char*)volume.root.inode.filename,
		sizeof(info->volume_name));
	strlcpy(info->fsh_name, "hammer2", sizeof(info->fsh_name));
	return B_OK;
}


static Key
Size(int fd)
{
	device_geometry geometry;
	if (ioctl(fd, B_GET_GEOMETRY, &geometry, sizeof(geometry)) == 0) {
		return Key(geometry.bytes_per_sector) * geometry.sectors_per_track
			* geometry.cylinder_count * geometry.head_count;
	}
	struct stat st;
	return fstat(fd, &st) == 0 ? st.st_size : 0;
}


static status_t
MountVolume(fs_volume* fs, const char* path, uint32 flags, const char* args,
	ino_t* id)
{
	bool ro = (flags & B_MOUNT_READ_ONLY) != 0;
	int device = open(path, ro ? O_RDONLY : O_RDWR);
	if (device < 0)
		return B_IO_ERROR;
	Mount* volume = new(std::nothrow) Mount(device, Size(device));
	if (!volume) {
		close(device);
		return B_NO_MEMORY;
	}
	const char* label = args && !strncmp(args, "pfs=", 4) ? args + 4 : NULL;
	status_t status = volume->Volume::Mount(label, ro);
	if (status == B_OK)
		status = InitIndices(*volume);
	if (status == B_OK)
		status = volume->TrackMount();
#ifndef FS_SHELL
	if (status == B_OK && !volume->readOnly) {
		volume->wake = create_sem(0, "hammer2 flush");
		if (volume->wake < 0)
			status = volume->wake;
		else {
			volume->worker = spawn_kernel_thread(Flusher, "hammer2 flusher",
				B_NORMAL_PRIORITY, volume);
			if (volume->worker < 0)
				status = volume->worker;
			else
				status = resume_thread(volume->worker);
		}
	}
#endif
	if (status == B_OK) {
		fs->private_volume = volume;
		fs->ops = &sVolumeOps;
		*id = 1;
		status = publish_vnode(fs, 1, &volume->root, &sNodeOps, S_IFDIR, 0);
	}
	if (status != B_OK)
		delete volume;
	return status;
}


static float
Identify(int fd, partition_data* partition, void** cookie)
{
	Volume* volume = new(std::nothrow) Volume(fd, partition->size);
	if (!volume || volume->Mount(NULL, true) != B_OK) {
		delete volume;
		return -1;
	}
	*cookie = volume;
	return 0.9f;
}


static status_t
Scan(int, partition_data* partition, void* cookie)
{
	Volume& volume = *(Volume*)cookie;
	partition->status = B_PARTITION_VALID;
	partition->flags |= B_PARTITION_FILE_SYSTEM;
	partition->content_size = volume.size;
	partition->block_size = kUnit;
	partition->content_name = strdup((const char*)volume.root.inode.filename);
	return partition->content_name ? B_OK : B_NO_MEMORY;
}


static void
FreeIdentify(partition_data*, void* cookie)
{
	delete (Volume*)cookie;
}


static uint32
Operations(partition_data*, uint32 mask)
{
	return kOperations & mask;
}


static status_t
Initialize(int fd, partition_id partition, const char* name, const char*, off_t bytes,
	disk_job_id)
{
	Volume* volume = new(std::nothrow) Volume(fd, bytes > 0 ? bytes : Size(fd));
	if (!volume)
		return B_NO_MEMORY;
	status_t result = volume->Format(name);
	delete volume;
	if (result == B_OK)
		result = scan_partition(partition);
	return result;
}


static status_t
StandardOps(int32 op, ...)
{
	return op == B_MODULE_INIT || op == B_MODULE_UNINIT ? B_OK : B_ERROR;
}


fs_volume_ops sVolumeOps = {
	Unmount, Info, NULL, Sync, GetNode,
	OpenIndexDir, CloseIndexDir, FreeIndexDir, ReadIndexDir, RewindIndexDir,
	CreateIndex, RemoveIndex, IndexStat,
	OpenQuery, CloseIndexDir, FreeQuery, ReadQuery, RewindQuery
};


fs_vnode_ops sNodeOps = {
	Lookup, NULL, PutNode, PutNode,
	CanPage, ReadPages, WritePages, NULL, NULL, NULL,
	Ioctl, NULL, NULL, NULL, FileSync,
	ReadLink, MakeSymlink, Link, Unlink, Rename,
	Access, ReadStat, WriteStat, NULL,
	Create, Open, Close, Close, Read, Write,
	MakeDir, RemoveDir, OpenDir, Close, FreeDir, ReadDir, RewindDir,
	OpenAttrDir, Close, FreeDir, ReadAttrDir, RewindAttrDir,
	CreateAttr, OpenAttr, Close, FreeAttr, ReadAttr, WriteAttr,
	ReadAttrStat, WriteAttrStat, RenameAttr, RemoveAttr
};


file_system_module_info sModule = {
	{"file_systems/hammer2" B_CURRENT_FS_API_VERSION, 0, StandardOps},
	"hammer2", "HAMMER2", kOperations,
	Identify, Scan, FreeIdentify, NULL, MountVolume, Operations,
	NULL, NULL, NULL, NULL, NULL, NULL,
	NULL, NULL, NULL, NULL, NULL, NULL, Initialize, NULL
};

} // namespace


module_info* modules[] = {
	(module_info*)&sModule, NULL
};

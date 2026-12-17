// SPDX-License-Identifier: MIT
// Included by the VFS adapter. Attribute values are ordinary file inodes in
// a hidden HAMMER2 directory belonging to the file, not to a path.

struct AttrCookie {
	Node* node;
	int flags;
};


static void
AttrChanged(fs_volume* fs, Node& owner, const char* name, int cause)
{
	owner.inode.meta.ctime = Now();
	owner.dirty = true;
	((Mount*)fs->private_volume)->dirty = true;
	LiveChange(fs, owner, name, cause);
	notify_attribute_changed(fs->id, owner.inode.meta.iparent,
		owner.inode.meta.inum, name, cause);
	notify_stat_changed(fs->id, owner.inode.meta.iparent,
		owner.inode.meta.inum, B_STAT_CHANGE_TIME);
}


static status_t
OpenAttrDir(fs_volume* fs, fs_vnode* vnode, void** cookie)
{
	status_t status = Access(fs, vnode, R_OK);
	if (status != B_OK)
		return status;
	*cookie = new(std::nothrow) Key(HAMMER2_DIRHASH_VISIBLE);
	return *cookie ? B_OK : B_NO_MEMORY;
}


static status_t
ReadAttrDir(fs_volume* fs, fs_vnode* vnode, void* cookie, struct dirent* entry,
	size_t bytes, uint32* count)
{
	Locked guard(fs);
	Node* dir;
	status_t status = guard.volume.Directory(Private(vnode), false, false, dir);
	if (status == B_ENTRY_NOT_FOUND) {
		*count = 0;
		return B_OK;
	}
	if (status != B_OK)
		return status;
	fs_vnode wrapper = {dir, &sNodeOps};
	return ReadDir(fs, &wrapper, cookie, entry, bytes, count);
}


static status_t
RewindAttrDir(fs_volume*, fs_vnode*, void* cookie)
{
	*(Key*)cookie = HAMMER2_DIRHASH_VISIBLE;
	return B_OK;
}


static status_t
GetAttr(fs_volume* fs, fs_vnode* vnode, const char* name, uint32 type,
	int flags, bool create, void** cookie)
{
	if (!name[0] || strlen(name) >= B_ATTR_NAME_LENGTH)
		return B_BAD_VALUE;
	Locked guard(fs);
	Volume& volume = guard.volume;
	bool writing = create || (flags & O_RWMASK) != O_RDONLY || (flags & O_TRUNC);
	status_t status = Access(fs, vnode, writing ? W_OK : R_OK);
	if (status != B_OK)
		return status;
	Node& owner = Private(vnode);
	Node* dir;
	status = volume.Directory(owner, false, create, dir);
	if (status != B_OK)
		return status;
	AttrCookie* handle = new(std::nothrow) AttrCookie;
	if (!handle)
		return B_NO_MEMORY;
	Node* value = NULL;
	status = volume.Auxiliary(*dir, name, value);
	if (status == B_ENTRY_NOT_FOUND && create) {
		status = volume.Create(*dir, name, HAMMER2_OBJTYPE_REGFILE, 0600, value);
		if (status == B_OK) {
			value->inode.meta.reservedD8 = kAttribute;
			value->inode.meta.reservedE8[0] = type;
			AttrChanged(fs, owner, name, B_ATTR_CREATED);
		}
	} else if (status == B_OK) {
		if (create && (flags & O_EXCL))
			status = B_FILE_EXISTS;
		else if (flags & O_TRUNC) {
			status = volume.Resize(*value, 0);
			if (status == B_OK)
				AttrChanged(fs, owner, name, B_ATTR_CHANGED);
		}
		if (status == B_OK && create) {
			value->inode.meta.reservedE8[0] = type;
			value->dirty = volume.dirty = true;
		}
	}
	if (status != B_OK) {
		delete handle;
		return status;
	}
	value->pins++;
	handle->node = value;
	handle->flags = flags;
	*cookie = handle;
	return B_OK;
}


static status_t
CreateAttr(fs_volume* fs, fs_vnode* vnode, const char* name, uint32 type,
	int flags, void** cookie)
{
	return GetAttr(fs, vnode, name, type, flags, true, cookie);
}


static status_t
OpenAttr(fs_volume* fs, fs_vnode* vnode, const char* name, int flags, void** cookie)
{
	return GetAttr(fs, vnode, name, 0, flags, false, cookie);
}


static status_t
FreeAttr(fs_volume* fs, fs_vnode*, void* cookie)
{
	Locked guard(fs);
	Node& value = *((AttrCookie*)cookie)->node;
	if (--value.pins == 0 && !value.inode.meta.nlinks)
		guard.volume.dirty = true;
	delete (AttrCookie*)cookie;
	return B_OK;
}


static status_t
AttrIO(fs_volume* fs, fs_vnode* vnode, void* cookie, off_t pos,
	void* data, size_t* size, bool writing)
{
	AttrCookie& handle = *(AttrCookie*)cookie;
	if (pos < 0 || (writing && (handle.flags & O_RWMASK) == O_RDONLY)
		|| (!writing && (handle.flags & O_RWMASK) == O_WRONLY))
		return B_BAD_VALUE;
	size_t wanted = *size;
	*size = 0;
	if (!wanted)
		return B_OK;
	char* block = (char*)malloc(wanted > kBlock ? kBlock : wanted);
	if (!block)
		return B_NO_MEMORY;
	status_t status = B_OK;
	while (*size < wanted) {
		size_t n = wanted - *size;
		if (n > kBlock)
			n = kBlock;
		char* bytes = (char*)data + *size;
		if (writing) {
			status = user_memcpy(block, bytes, n);
			if (status != B_OK)
				break;
		}
		{
			Locked guard(fs);
			Node& value = *handle.node;
			if (writing) {
				if (handle.flags & O_APPEND)
					pos = value.inode.meta.size;
				status = guard.volume.Write(value, pos, block, n);
				if (status == B_OK && value.inode.meta.nlinks)
					AttrChanged(fs, Private(vnode), (const char*)value.inode.filename,
						B_ATTR_CHANGED);
			} else
				status = guard.volume.Read(value, pos, block, n);
		}
		if (status != B_OK || !n)
			break;
		if (!writing) {
			status = user_memcpy(bytes, block, n);
			if (status != B_OK)
				break;
		}
		*size += n;
		pos += n;
	}
	free(block);
	return *size ? B_OK : status;
}


static status_t
ReadAttr(fs_volume* fs, fs_vnode* vnode, void* cookie, off_t pos,
	void* data, size_t* size)
{
	return AttrIO(fs, vnode, cookie, pos, data, size, false);
}


static status_t
WriteAttr(fs_volume* fs, fs_vnode* vnode, void* cookie, off_t pos,
	const void* data, size_t* size)
{
	return AttrIO(fs, vnode, cookie, pos, const_cast<void*>(data), size, true);
}


static status_t
ReadAttrStat(fs_volume* fs, fs_vnode*, void* cookie, struct stat* st)
{
	Locked guard(fs);
	Node* value = ((AttrCookie*)cookie)->node;
	fs_vnode wrapper = {value, &sNodeOps};
	status_t status = ReadStat(fs, &wrapper, st);
	st->st_type = value->inode.meta.reservedE8[0];
	return status;
}


static status_t
WriteAttrStat(fs_volume* fs, fs_vnode* vnode, void* cookie,
	const struct stat* st, int mask)
{
	Locked guard(fs);
	AttrCookie& handle = *(AttrCookie*)cookie;
	if ((handle.flags & O_RWMASK) == O_RDONLY)
		return B_NOT_ALLOWED;
	if (mask != B_STAT_SIZE || st->st_size < 0)
		return B_NOT_SUPPORTED;
	status_t result = guard.volume.Resize(*handle.node, st->st_size);
	if (result == B_OK)
		AttrChanged(fs, Private(vnode), (const char*)handle.node->inode.filename,
			B_ATTR_CHANGED);
	return result;
}


static status_t
RemoveAttr(fs_volume* fs, fs_vnode* vnode, const char* name)
{
	Locked guard(fs);
	Node& owner = Private(vnode);
	Node* dir;
	Node* value;
	status_t result = Access(fs, vnode, W_OK);
	if (result == B_OK)
		result = guard.volume.Directory(owner, false, false, dir);
	if (result == B_OK)
		result = guard.volume.Auxiliary(*dir, name, value);
	if (result != B_OK)
		return result;
	size_t index;
	result = guard.volume.Lookup(*dir, name, index);
	if (result != B_OK)
		return result;
	dir->refs.Remove(index);
	dir->Changed();
	value->inode.meta.nlinks = 0;
	value->dirty = true;
	AttrChanged(fs, owner, name, B_ATTR_REMOVED);
	return B_OK;
}


static status_t
RenameAttr(fs_volume* fs, fs_vnode* from, const char* name,
	fs_vnode* to, const char* newName)
{
	if (strlen(newName) >= B_ATTR_NAME_LENGTH)
		return B_NAME_TOO_LONG;
	Locked guard(fs);
	Node* source;
	Node* target;
	Node* value;
	status_t result = Access(fs, from, W_OK);
	if (result == B_OK)
		result = Access(fs, to, W_OK);
	if (result == B_OK)
		result = guard.volume.Directory(Private(from), false, false, source);
	if (result == B_OK)
		result = guard.volume.Auxiliary(*source, name, value);
	if (result == B_OK)
		result = guard.volume.Directory(Private(to), false, true, target);
	if (result != B_OK)
		return result;
	size_t index;
	result = guard.volume.Lookup(*source, name, index);
	if (result != B_OK)
		return result;
	Key key = source->refs.items[index].key;
	result = guard.volume.Link(*target, newName, *value);
	if (result != B_OK)
		return result;
	source->refs.Remove(source->refs.Find(key));
	source->Changed();
	value->inode.meta.nlinks--;
	value->inode.meta.iparent = target->inode.meta.inum;
	value->inode.meta.name_key = NameKey(newName);
	value->inode.meta.name_len = strlen(newName);
	memset(value->inode.filename, 0, sizeof(value->inode.filename));
	memcpy(value->inode.filename, newName, strlen(newName));
	AttrChanged(fs, Private(from), name, B_ATTR_REMOVED);
	AttrChanged(fs, Private(to), newName, B_ATTR_CREATED);
	return B_OK;
}

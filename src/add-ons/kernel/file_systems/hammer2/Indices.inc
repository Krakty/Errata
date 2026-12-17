// SPDX-License-Identifier: MIT
// Ordered, fixed-size keys in native HAMMER2 file trees. Each key refers to
// a directory entry, so two names for the same inode remain distinguishable.
// Only the index directory holds links to the index files.

struct IndexRecord {
	Key id;
	Key parent;
	Key dirKey;
	uint32 type;
	uint32 length;
	uint8 value[256];
};

static_assert(sizeof(IndexRecord) == 288, "index record layout");


static int
KeySize(uint32 type)
{
	switch (type) {
		case B_STRING_TYPE:
		case B_MIME_STRING_TYPE:
			return 0;
		case B_INT32_TYPE:
		case B_UINT32_TYPE:
		case B_FLOAT_TYPE:
			return 4;
		case B_INT64_TYPE:
		case B_UINT64_TYPE:
		case B_DOUBLE_TYPE:
			return 8;
		default:
			return -1;
	}
}


static int
CompareRecord(const void* left, const void* right)
{
	const IndexRecord& a = *(const IndexRecord*)left;
	const IndexRecord& b = *(const IndexRecord*)right;
	int order = QueryParser::compareKeys(a.type, a.value, a.length, b.value, b.length);
	if (order)
		return order;
	if (a.parent != b.parent)
		return a.parent < b.parent ? -1 : 1;
	return a.dirKey == b.dirKey ? 0 : a.dirKey < b.dirKey ? -1 : 1;
}


static status_t
GetValue(Volume& volume, Node& node, const char* name, uint8* buffer,
	size_t& size, int32& type)
{
	Node* dir;
	Node* attribute;
	status_t status = volume.Directory(node, false, false, dir);
	if (status == B_OK)
		status = volume.Auxiliary(*dir, name, attribute);
	if (status != B_OK)
		return status;
	type = attribute->inode.meta.reservedE8[0];
	if (size > 255)
		size = 255;
	status = volume.Read(*attribute, 0, buffer, size);
	if (status == B_OK && (type == B_STRING_TYPE || type == B_MIME_STRING_TYPE)) {
		if (size && buffer[size - 1] == 0)
			size--;
		buffer[size] = 0;
	}
	return status;
}


struct Records {
	Records() : rows(NULL), count(0), capacity(0) {}
	~Records() { free(rows); }

	status_t Add(const IndexRecord& row)
	{
		if (count == capacity) {
			size_t next = capacity ? capacity * 2 : 16;
			if (next > SIZE_MAX / sizeof(IndexRecord))
				return B_NO_MEMORY;
			void* memory = realloc(rows, next * sizeof(IndexRecord));
			if (!memory)
				return B_NO_MEMORY;
			rows = (IndexRecord*)memory;
			capacity = next;
		}
		rows[count++] = row;
		return B_OK;
	}

	IndexRecord* rows;
	size_t count;
	size_t capacity;
};


// Bulk-load leaves first, then successively smaller levels containing
// the high key of each child. Each level starts on a HAMMER2 block.
// Children and the next leaf are implicit in the page number.
const size_t kFanout = kBlock / sizeof(IndexRecord);
const Key kIndexFormat = 1;


static Key
PageCount(Key entries)
{
	return (entries + kFanout - 1) / kFanout;
}


static status_t
SaveTree(Volume& volume, Node& index, Records& keys)
{
	size_t capacity = keys.count < kFanout ? keys.count : kFanout;
	uint8* previous = capacity ? (uint8*)malloc(capacity * sizeof(IndexRecord)) : NULL;
	if (capacity && !previous)
		return B_NO_MEMORY;
	status_t result = B_OK;
	size_t count = keys.count;
	Key offset = 0;
	while (count > 0 && result == B_OK) {
		size_t pages = PageCount(count);
		for (size_t page = 0; page < pages; page++) {
			size_t first = page * kFanout;
			size_t entries = count - first;
			if (entries > kFanout)
				entries = kFanout;
			size_t length = entries * sizeof(IndexRecord);
			size_t n = length;
			result = volume.Read(index, offset, previous, n);
			if (result != B_OK)
				break;
			IndexRecord* block = keys.rows + first;
			if (n != length || memcmp(previous, block, length) != 0) {
				result = volume.Write(index, offset, block, length);
				if (result != B_OK)
					break;
			}
			keys.rows[page] = block[entries - 1];
			offset += pages == 1 ? length : kBlock;
		}
		count = pages == 1 ? 0 : pages;
	}
	free(previous);
	if (result == B_OK && index.inode.meta.size != offset)
		result = volume.Resize(index, offset);
	if (result == B_OK && (index.inode.meta.reservedE8[1] != keys.count
		|| index.inode.meta.reservedE8[2] != kIndexFormat)) {
		index.inode.meta.reservedE8[1] = keys.count;
		index.inode.meta.reservedE8[2] = kIndexFormat;
		index.dirty = volume.dirty = true;
	}
	return result;
}


static status_t
LoadNodes(Volume& volume)
{
	// Resolve unloaded directories before walking the cache. New inodes
	// enter the PFS blockset only when Volume::Sync publishes the root.
	for (size_t i = 0; i < volume.root.refs.count; i++) {
		const Ref& ref = volume.root.refs.items[i];
		if (ref.type != HAMMER2_BREF_TYPE_INODE)
			continue;
		Node* node;
		status_t result = volume.GetNode(ref.key, node);
		if (result != B_OK)
			return result;
	}

	return B_OK;
}


static status_t
BuildIndex(Volume& volume, Node& index, const char* attribute)
{
	Records keys;
	for (Node* dir = &volume.root; dir; dir = dir->next) {
		const hammer2_inode_meta& m = dir->inode.meta;
		if (m.type != HAMMER2_OBJTYPE_DIRECTORY || !m.nlinks
			|| m.reservedD8 == kIndices || m.reservedD8 == kAttributes)
			continue;
		for (size_t i = 0; i < dir->refs.count; i++) {
			const Ref& ref = dir->refs.items[i];
			if (ref.type != HAMMER2_BREF_TYPE_DIRENT)
				continue;
			IndexRecord row = {};
			row.parent = m.inum;
			row.id = ref.embed.dirent.inum;
			row.dirKey = ref.key;
			row.type = index.inode.meta.reservedE8[0];
			Node* node;
			status_t status = volume.GetNode(row.id, node);
			if (status != B_OK)
				return status;
			if (strcmp(attribute, "name") == 0) {
				status = volume.EntryName(ref, (char*)row.value);
				if (status != B_OK)
					return status;
				row.length = ref.embed.dirent.namlen;
			} else if (!strcmp(attribute, "size") || !strcmp(attribute, "last_modified")) {
				if (S_ISDIR(Mode(*node)))
					continue;
				Key value = !strcmp(attribute, "size") ? node->inode.meta.size
					: node->inode.meta.mtime / 1000000;
				memcpy(row.value, &value, sizeof(value));
				row.length = sizeof(value);
			} else {
				size_t size = sizeof(row.value);
				int32 type;
				status = GetValue(volume, *node, attribute, row.value, size, type);
				if (status == B_ENTRY_NOT_FOUND)
					continue;
				if (status != B_OK)
					return status;
				if ((uint32)type != row.type
					&& !(row.type == B_STRING_TYPE && type == B_MIME_STRING_TYPE))
					continue;
				if (size < (size_t)KeySize(row.type))
					continue;
				row.length = size;
			}
			status = keys.Add(row);
			if (status != B_OK)
				return status;
		}
	}
	if (keys.count)
		qsort(keys.rows, keys.count, sizeof(IndexRecord), CompareRecord);

	return SaveTree(volume, index, keys);
}


static status_t
UpdateIndices(Mount& volume)
{
	if (!volume.indices || !volume.dirty || volume.readOnly)
		return B_OK;
	status_t loaded = LoadNodes(volume);
	if (loaded != B_OK)
		return loaded;
	Node& dir = *volume.indices;
	for (size_t i = 0; i < dir.refs.count; i++) {
		char name[256];
		status_t status = volume.EntryName(dir.refs.items[i], name, true);
		Node* node;
		if (status == B_OK)
			status = volume.Auxiliary(dir, name, node);
		if (status == B_OK)
			status = BuildIndex(volume, *node, name);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


static status_t
AddIndex(Mount& volume, const char* name, uint32 type)
{
	if (!volume.indices || KeySize(type) < 0 || !name[0]
		|| strlen(name) >= B_ATTR_NAME_LENGTH)
		return B_BAD_VALUE;
	Node* index;
	status_t status = volume.Create(*volume.indices, name,
		HAMMER2_OBJTYPE_REGFILE, 0600, index);
	if (status == B_OK) {
		index->inode.meta.reservedD8 = kIndex;
		index->inode.meta.reservedE8[0] = type;
	}
	return status;
}


static status_t
InitIndices(Mount& volume)
{
	status_t status = volume.Directory(volume.root, true, !volume.readOnly,
		volume.indices);
	if (status == B_ENTRY_NOT_FOUND && volume.readOnly)
		return B_OK;
	if (status != B_OK || volume.readOnly)
		return status;
	// A native writer advances the volume transaction without maintaining
	// RenkuOS indexes. Rebuild before serving the first query or flush.
	if (volume.root.inode.meta.reservedE8[2] != volume.header.modify_tid)
		volume.dirty = true;
	if (volume.indices->refs.count) {
		for (size_t i = 0; i < volume.indices->refs.count; i++) {
			Node* index;
			status = volume.GetNode(volume.indices->refs.items[i].embed.dirent.inum, index);
			if (status != B_OK)
				return status;
			if (index->inode.meta.reservedE8[2] != kIndexFormat)
				volume.dirty = true;
		}
		return B_OK;
	}
	status = AddIndex(volume, "name", B_STRING_TYPE);
	if (status == B_OK)
		status = AddIndex(volume, "size", B_INT64_TYPE);
	if (status == B_OK)
		status = AddIndex(volume, "last_modified", B_INT64_TYPE);
	return status;
}


static status_t
OpenIndexDir(fs_volume* fs, void** cookie)
{
	Locked guard(fs);
	if (!guard.volume.indices)
		return B_ENTRY_NOT_FOUND;
	*cookie = new(std::nothrow) Key(HAMMER2_DIRHASH_VISIBLE);
	return *cookie ? B_OK : B_NO_MEMORY;
}


static status_t
CloseIndexDir(fs_volume*, void*)
{
	return B_OK;
}


static status_t
FreeIndexDir(fs_volume*, void* cookie)
{
	delete (Key*)cookie;
	return B_OK;
}


static status_t
ReadIndexDir(fs_volume* fs, void* cookie, struct dirent* entry, size_t size,
	uint32* count)
{
	Locked guard(fs);
	fs_vnode dir = {guard.volume.indices, &sNodeOps};
	return ReadDir(fs, &dir, cookie, entry, size, count);
}


static status_t
RewindIndexDir(fs_volume* fs, void* cookie)
{
	return RewindAttrDir(fs, NULL, cookie);
}


static status_t
CreateIndex(fs_volume* fs, const char* name, uint32 type, uint32)
{
	Locked guard(fs);
	if (guard.volume.readOnly)
		return B_READ_ONLY_DEVICE;
	if (geteuid() != 0)
		return B_NOT_ALLOWED;
	return AddIndex(guard.volume, name, type);
}


static status_t
RemoveIndex(fs_volume* fs, const char* name)
{
	Locked guard(fs);
	if (guard.volume.readOnly)
		return B_READ_ONLY_DEVICE;
	if (geteuid() != 0 || !strcmp(name, "name") || !strcmp(name, "size")
		|| !strcmp(name, "last_modified"))
		return B_NOT_ALLOWED;
	Node& dir = *guard.volume.indices;
	Node* node;
	status_t status = guard.volume.Auxiliary(dir, name, node);
	if (status != B_OK)
		return status;
	size_t i;
	status = guard.volume.Lookup(dir, name, i);
	if (status != B_OK)
		return status;
	dir.refs.Remove(i);
	dir.Changed();
	node->inode.meta.nlinks = 0;
	node->dirty = guard.volume.dirty = true;
	return B_OK;
}


static status_t
IndexStat(fs_volume* fs, const char* name, struct stat* st)
{
	Locked guard(fs);
	if (!guard.volume.indices)
		return B_ENTRY_NOT_FOUND;
	Node* node;
	status_t status = guard.volume.Auxiliary(*guard.volume.indices, name, node);
	if (status != B_OK)
		return status;
	fs_vnode vnode = {node, &sNodeOps};
	status = ReadStat(fs, &vnode, st);
	st->st_type = node->inode.meta.reservedE8[0];
	return status;
}

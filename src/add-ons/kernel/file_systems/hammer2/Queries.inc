// SPDX-License-Identifier: MIT
// Adapter for the same expression parser and evaluator used by BFS.
struct QueryPolicy {
	typedef fs_volume Context;
	static const int32 kMaxFileNameLength = 256;

	struct Node {
		Mount* volume;
		Hammer2::Node* file;
	};

	struct Entry {
		Node node;
		Key parent;
		char name[256];
	};

	struct NodeHolder {
		Entry entry;
	};

	struct Index {
		explicit Index(Context* context)
			: volume((Mount*)context->private_volume), file(NULL) {}
		Mount* volume;
		Hammer2::Node* file;
	};

	struct IndexIterator {
		// Keep a private block-reference snapshot so an index update between
		// readdir calls cannot shift a cursor. Data blocks are COW.
		Mount* volume;
		Hammer2::Node file;
		Key count;
		Key cursor;
		uint32 type;
		IndexRecord* rows;
		IndexRecord embedded;

		~IndexIterator()
		{
			Hammer2::Node** link = &volume->cursors;
			while (*link && *link != &file)
				link = &(*link)->next;
			if (*link)
				*link = file.next;
		}

		status_t LoadPage(Key number, size_t entries)
		{
			size_t size = entries * sizeof(IndexRecord);
			CachedPage* page = NULL;
			if (file.inode.meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA) {
				if (entries != 1 || number != 0 || file.inode.meta.size != size)
					return B_BAD_DATA;
				memcpy(&embedded, file.inode.u.data, size);
				rows = &embedded;
			} else {
				Key offset = number * kBlock;
				size_t i = file.refs.Find(offset);
				if (i == file.refs.count || file.refs.items[i].key != offset)
					return B_BAD_DATA;
				const Ref& ref = file.refs.items[i];
				for (size_t j = 0; j < 16; j++) {
					CachedPage* cached = volume->pages[j];
					if (cached && cached->length == size && cached->type == type
						&& memcmp(&cached->ref, &ref, sizeof(ref)) == 0) {
						volume->stats.pageHits++;
						rows = (IndexRecord*)cached->data;
						return B_OK;
					}
				}
				volume->stats.pageMisses++;
				CachedPage*& slot = volume->pages[volume->replace++ % 16];
				if (!slot)
					slot = new(std::nothrow) CachedPage;
				if (!slot)
					return B_NO_MEMORY;
				page = slot;
				page->length = 0;
				page->ref = ref;
				page->type = type;
				rows = (IndexRecord*)page->data;
				status_t status = volume->Read(file, offset, rows, size);
				if (status != B_OK)
					return status;
				if (size != entries * sizeof(IndexRecord))
					return B_BAD_DATA;
			}
			for (size_t i = 0; i < entries; i++) {
				if (rows[i].type != type || rows[i].length > 255
					|| rows[i].length < (uint32)KeySize(type))
					return B_BAD_DATA;
			}
			if (page)
				page->length = size;
			return B_OK;
		}
	};

	static dev_t ContextGetVolumeID(Context* context) { return context->id; }
	static ino_t EntryGetParentID(Entry* entry) { return entry->parent; }
	static Node* EntryGetNode(Entry* entry) { return &entry->node; }
	static ino_t EntryGetNodeID(Entry* entry) { return entry->node.file->inode.meta.inum; }

	static ssize_t EntryGetName(Entry* entry, void* buffer, size_t size)
	{
		size_t length = strlen(entry->name) + 1;
		if (length > size)
			return B_BUFFER_OVERFLOW;
		memcpy(buffer, entry->name, length);
		return length;
	}

	static const char* EntryGetNameNoCopy(NodeHolder&, Entry* entry)
	{
		return entry->name;
	}

	static status_t IndexSetTo(Index& index, const char* name)
	{
		return index.volume->Auxiliary(*index.volume->indices, name, index.file);
	}

	static void IndexUnset(Index& index) { index.file = NULL; }
	static int32 IndexGetSize(Index& index)
	{
		return index.file->inode.meta.size / kBlock + 1;
	}

	static uint32 IndexGetType(Index& index)
	{
		return index.file->inode.meta.reservedE8[0];
	}

	static int32 IndexGetKeySize(Index& index) { return KeySize(IndexGetType(index)); }

	static IndexIterator* IndexCreateIterator(Index& index)
	{
		const hammer2_inode_meta& m = index.file->inode.meta;
		if (m.reservedE8[2] != kIndexFormat || m.reservedE8[1] > m.size / sizeof(IndexRecord)
			|| m.size > index.volume->size || IndexGetKeySize(index) < 0)
			return NULL;
		IndexIterator* it = new(std::nothrow) IndexIterator;
		if (!it)
			return NULL;
		it->volume = index.volume;
		it->file.inode = index.file->inode;
		const Refs& refs = index.file->refs;
		if (refs.count) {
			size_t bytes = refs.count * sizeof(Ref);
			it->file.refs.items = (Ref*)malloc(bytes);
			if (!it->file.refs.items) {
				delete it;
				return NULL;
			}
			memcpy(it->file.refs.items, refs.items, bytes);
			it->file.refs.count = it->file.refs.capacity = refs.count;
		}
		it->file.next = index.volume->cursors;
		index.volume->cursors = &it->file;
		it->cursor = 0;
		it->type = IndexGetType(index);
		it->count = m.reservedE8[1];
		return it;
	}


	static void IndexIteratorDelete(IndexIterator* it) { delete it; }

	static status_t IndexIteratorFind(IndexIterator* it, const void* key, size_t size)
	{
		Key starts[8] = {};
		Key counts[8] = {it->count};
		int depth = 0;
		while (counts[depth] > kFanout) {
			if (depth == 7)
				return B_BAD_DATA;
			counts[depth + 1] = PageCount(counts[depth]);
			starts[depth + 1] = starts[depth] + counts[depth + 1];
			depth++;
		}
		Key child = 0;
		for (; depth >= 0; depth--) {
			Key base = child * kFanout;
			if (base >= counts[depth])
				break;
			size_t end = std::min<Key>(kFanout, counts[depth] - base);
			status_t status = it->LoadPage(starts[depth] + child, end);
			if (status != B_OK)
				return status;
			size_t first = 0;
			size_t last = end;
			bool found = false;
			while (first < last) {
				size_t mid = first + (last - first) / 2;
				const IndexRecord& row = it->rows[mid];
				int order = QueryParser::compareKeys(it->type, row.value, row.length,
					key, size);
				if (order < 0)
					first = mid + 1;
				else {
					found |= order == 0;
					last = mid;
				}
			}
			if (first == end)
				break;
			child = base + first;
			if (depth == 0) {
				it->cursor = child;
				return found ? B_OK : B_ENTRY_NOT_FOUND;
			}
		}
		it->cursor = it->count;
		return B_ENTRY_NOT_FOUND;
	}


	static status_t IndexIteratorFetchNextEntry(IndexIterator* it, void* key,
		size_t* length, size_t capacity, size_t* duplicate)
	{
		if (it->cursor >= it->count)
			return B_ENTRY_NOT_FOUND;
		Key page = it->cursor / kFanout;
		size_t entries = std::min<Key>(kFanout, it->count - page * kFanout);
		status_t status = it->LoadPage(page, entries);
		if (status != B_OK)
			return status;
		const IndexRecord& row = it->rows[it->cursor++ % kFanout];
		if (row.length >= capacity)
			return B_BUFFER_OVERFLOW;
		memcpy(key, row.value, row.length);
		((uint8*)key)[row.length] = 0;
		*length = row.length;
		*duplicate = 0;
		return B_OK;
	}

	static status_t IndexIteratorGetEntry(Context* fs, IndexIterator* it,
		NodeHolder& holder, Entry** result)
	{
		Mount& volume = *(Mount*)fs->private_volume;
		const IndexRecord& row = it->rows[(it->cursor - 1) % kFanout];
		Hammer2::Node* parent;
		status_t status = volume.GetNode(row.parent, parent);
		if (status != B_OK)
			return status;
		size_t i = parent->refs.Find(row.dirKey);
		if (i >= parent->refs.count)
			return B_ENTRY_NOT_FOUND;
		const Ref& ref = parent->refs.items[i];
		if (ref.key != row.dirKey || ref.type != HAMMER2_BREF_TYPE_DIRENT
			|| ref.embed.dirent.inum != row.id)
			return B_ENTRY_NOT_FOUND;
		Entry& entry = holder.entry;
		entry.parent = row.parent;
		entry.node.volume = &volume;
		status = volume.GetNode(row.id, entry.node.file);
		if (status == B_OK)
			status = volume.EntryName(ref, entry.name);
		*result = &entry;
		return status;
	}

	static void IndexIteratorSkipDuplicates(IndexIterator*) {}
	static void IndexIteratorSuspend(IndexIterator*) {}
	static void IndexIteratorResume(IndexIterator*) {}

	static off_t NodeGetSize(Node* node) { return node->file->inode.meta.size; }
	static time_t NodeGetLastModifiedTime(Node* node)
	{
		return node->file->inode.meta.mtime / 1000000;
	}

	static status_t NodeGetAttribute(NodeHolder&, Node* node, const char* name,
		uint8*& buffer, size_t* size, int32* type)
	{
		return GetValue(*node->volume, *node->file, name, buffer, *size, *type);
	}
};


typedef QueryParser::Query<QueryPolicy> QueryEngine;


struct QueryCookie {
	QueryEngine* query;
	QueryCookie* next;
	port_id port;
	uint32 token;
	Records matches;
};


// Remember membership per directory entry while a live query is open.
// This also handles compound predicates and hard links when an attribute
// has been truncated, replaced or removed by the time we get here.
static status_t
UpdateMatch(fs_volume* fs, QueryCookie& cookie, Node& node, Key parent,
	const char* name, bool initial, const char* attribute, int cause,
	Key oldParent = 0, const char* oldName = NULL)
{
	Records& matches = cookie.matches;
	Key id = node.inode.meta.inum;
	size_t i = 0;
	if (!initial) {
		for (; i < matches.count; i++) {
			const IndexRecord& row = matches.rows[i];
			if (row.id == id && row.parent == (oldName ? oldParent : parent)
				&& !strcmp((const char*)row.value, oldName ? oldName : name))
				break;
		}
	} else
		i = matches.count;
	bool before = i < matches.count;
	QueryPolicy::Entry entry = {{(Mount*)fs->private_volume, &node}, parent, {}};
	if (name)
		strlcpy(entry.name, name, sizeof(entry.name));
	bool after = name && cookie.query->GetExpression()->Root()->Match(&entry,
		&entry.node) == QueryParser::MATCH_OK;
	bool watch = (cookie.query->Flags() & B_QUERY_WATCH_ALL) != 0;
	if (after && (!before || oldName)) {
		IndexRecord row = {};
		row.parent = parent;
		row.id = id;
		strcpy((char*)row.value, name);
		if (before)
			matches.rows[i] = row;
		else {
			status_t status = matches.Add(row);
			if (status != B_OK)
				return status;
		}
	} else if (before && !after)
		matches.rows[i] = matches.rows[--matches.count];
	if (initial)
		return B_OK;
	if (before && after && oldName && watch) {
		notify_query_entry_moved(cookie.port, cookie.token, fs->id,
			oldParent, oldName, parent, name, id);
	} else {
		if (before && (!after || oldName))
			notify_query_entry_removed(cookie.port, cookie.token, fs->id,
				oldName ? oldParent : parent, oldName ? oldName : name, id);
		if (after && (!before || oldName))
			notify_query_entry_created(cookie.port, cookie.token, fs->id, parent, name, id);
		if (watch && before && after && attribute)
			notify_query_attribute_changed(cookie.port, cookie.token, fs->id,
				parent, id, attribute, cause);
	}
	return B_OK;
}


static void
LiveEntry(fs_volume* fs, Node& node, Key parent, const char* name,
	Key oldParent, const char* oldName)
{
	for (QueryCookie* q = ((Mount*)fs->private_volume)->queries; q; q = q->next)
		UpdateMatch(fs, *q, node, parent, name, false, NULL, 0, oldParent, oldName);
}


static status_t
VisitLinks(fs_volume* fs, QueryCookie& cookie, Node* owner, const char* attr, int cause)
{
	Mount& volume = *(Mount*)fs->private_volume;
	for (Node* dir = &volume.root; dir; dir = dir->next) {
		const hammer2_inode_meta& m = dir->inode.meta;
		if (m.type != HAMMER2_OBJTYPE_DIRECTORY || !m.nlinks
			|| m.reservedD8 == kAttributes || m.reservedD8 == kIndices)
			continue;
		for (size_t i = 0; i < dir->refs.count; i++) {
			const Ref& ref = dir->refs.items[i];
			if (ref.type != HAMMER2_BREF_TYPE_DIRENT
				|| (owner && ref.embed.dirent.inum != owner->inode.meta.inum))
				continue;
			char name[256];
			Node* file;
			status_t status = volume.EntryName(ref, name);
			if (status == B_OK)
				status = volume.GetNode(ref.embed.dirent.inum, file);
			if (status == B_OK)
				status = UpdateMatch(fs, cookie, *file, m.inum, name, !owner, attr, cause);
			if (status != B_OK)
				return status;
		}
	}
	return B_OK;
}


static void
LiveChange(fs_volume* fs, Node& node, const char* name, int cause)
{
	for (QueryCookie* q = ((Mount*)fs->private_volume)->queries; q; q = q->next)
		VisitLinks(fs, *q, &node, name, cause);
}


static status_t
OpenQuery(fs_volume* fs, const char* expression, uint32 flags, port_id port,
	uint32 token, void** result)
{
	Locked guard(fs);
	if (!guard.volume.indices)
		return B_NOT_SUPPORTED;
	status_t status = UpdateIndices(guard.volume);
	if (status != B_OK)
		return status;
	QueryCookie* cookie = new(std::nothrow) QueryCookie;
	if (!cookie)
		return B_NO_MEMORY;
	cookie->query = NULL;
	cookie->port = port;
	cookie->token = token;
	status = QueryEngine::Create(fs, expression, flags, port, token, cookie->query);
	if (status == B_OK && (flags & B_LIVE_QUERY)) {
		status = LoadNodes(guard.volume);
		if (status == B_OK)
			status = VisitLinks(fs, *cookie, NULL, NULL, 0);
		if (status == B_OK) {
			cookie->next = guard.volume.queries;
			guard.volume.queries = cookie;
		}
	}
	if (status != B_OK) {
		delete cookie->query;
		delete cookie;
		return status;
	}
	*result = cookie;
	return B_OK;
}


static status_t
FreeQuery(fs_volume* fs, void* data)
{
	Locked guard(fs);
	QueryCookie* cookie = (QueryCookie*)data;
	QueryCookie** link = &guard.volume.queries;
	while (*link && *link != cookie)
		link = &(*link)->next;
	if (*link)
		*link = cookie->next;
	cookie->query->Rewind();
	delete cookie->query;
	delete cookie;
	return B_OK;
}


static status_t
ReadQuery(fs_volume* fs, void* data, struct dirent* entry, size_t size, uint32* count)
{
	Locked guard(fs);
	if (!*count)
		return B_OK;
	*count = 0;
	status_t status = ((QueryCookie*)data)->query->GetNextEntry(entry, size);
	if (status == B_ENTRY_NOT_FOUND)
		return B_OK;
	if (status == B_OK)
		*count = 1;
	return status;
}


static status_t
RewindQuery(fs_volume* fs, void* data)
{
	Locked guard(fs);
	return ((QueryCookie*)data)->query->Rewind();
}

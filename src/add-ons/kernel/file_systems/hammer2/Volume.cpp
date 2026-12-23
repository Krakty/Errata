// SPDX-License-Identifier: MIT
#include <zlib.h>
#ifdef _KERNEL_MODE
#	include <util/Random.h>
#endif
#ifdef FS_SHELL
extern "C" int fssh_host_sync(int) __asm__("fsync");
#endif

#include "Volume.h"
#include "hammer2_lz4.h"
#include "xxhash.h"


namespace Hammer2 {

#define CHECK(call) do { status_t _error = (call); if (_error != B_OK) return _error; } while (0)

struct Buffer {
	explicit Buffer(size_t length = kBlock, char* storage = NULL)
		: data(storage ? storage : (char*)calloc(1, length)), owned(!storage) {}
	~Buffer() { if (owned) free(data); }
	char* data;
	bool owned;
};


#ifndef HAMMER2_BOOT
Key
Now()
{
#if defined(__HAIKU__) || defined(FS_SHELL)
	return real_time_clock_usecs();
#else
	timeval tv;
	gettimeofday(&tv, NULL);
	return (Key)tv.tv_sec * 1000000 + tv.tv_usec;
#endif
}


status_t
RandomID(hammer2_uuid& id)
{
#ifdef _KERNEL_MODE
	for (size_t i = 0; i < sizeof(id); i += 4) {
		uint32_t value = secure_random_value();
		memcpy(id.bytes + i, &value, sizeof(value));
	}
#else
	int random = open("/dev/urandom", O_RDONLY);
	if (random < 0)
		return B_IO_ERROR;
	ssize_t bytes = read(random, &id, sizeof(id));
	close(random);
	if (bytes != sizeof(id))
		return B_IO_ERROR;
#endif
	id.bytes[7] = (id.bytes[7] & 15) | 0x40;
	id.bytes[8] = (id.bytes[8] & 63) | 0x80;
	return B_OK;
}
#endif


#ifndef HAMMER2_BOOT
/*!	The index of the highest bit set in \a value, which must not be 0.
	(gcc 2, which builds the x86_gcc2 command line tools, has no
	__builtin_clzll().)
*/
static unsigned
highest_bit(Key value)
{
#if __GNUC__ >= 4
	return 63 - __builtin_clzll(value);
#else
	unsigned bit = 0;
	while ((value >>= 1) != 0)
		bit++;
	return bit;
#endif
}
#endif	// !HAMMER2_BOOT


static status_t
ReadAt(int fd, Key offset, void* data, size_t bytes)
{
#if defined(FS_SHELL) || defined(__HAIKU__)
	ssize_t result = read_pos(fd, offset, data, bytes);
#else
	ssize_t result = pread(fd, data, bytes, offset);
#endif
	return result == (ssize_t)bytes ? B_OK : B_IO_ERROR;
}


#ifndef HAMMER2_BOOT
static status_t
WriteAt(int fd, Key offset, const void* data, size_t bytes)
{
#if defined(FS_SHELL) || defined(__HAIKU__)
	ssize_t result = write_pos(fd, offset, data, bytes);
#else
	ssize_t result = pwrite(fd, data, bytes, offset);
#endif
	return result == (ssize_t)bytes ? B_OK : B_IO_ERROR;
}


static status_t
Barrier(int fd)
{
#ifdef FS_SHELL
	return ::fssh_host_sync(fd) == 0 ? B_OK : B_IO_ERROR;
#elif defined(_KERNEL_MODE)
	return ioctl(fd, B_FLUSH_DRIVE_CACHE) == 0 ? B_OK : B_IO_ERROR;
#else
	return fsync(fd) == 0 ? B_OK : B_IO_ERROR;
#endif
}
#endif


#if defined(__x86_64__) && !defined(HAMMER2_BOOT)
static uint32_t
HardwareCRC(const uint8_t* p, size_t size)
{
	Key crc = ~0U;
	while (size >= 8) {
		Key word;
		memcpy(&word, p, 8);
		asm("crc32q %1,%0" : "+r"(crc) : "r"(word));
		p += 8;
		size -= 8;
	}
	uint32_t tail = crc;
	while (size--) {
		asm("crc32b %1,%0" : "+r"(tail) : "rm"(*p));
		p++;
	}
	return ~tail;
}
#endif


static uint32_t
CRC(const void* data, size_t size)
{
	const uint8_t* bytes = (const uint8_t*)data;
#if defined(__x86_64__) && !defined(HAMMER2_BOOT)
	if (size >= 128) {
		uint32_t eax = 1, ebx, ecx, edx;
		asm("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
		if (ecx & (1U << 20))
			return HardwareCRC(bytes, size);
	}
#endif
	uint32_t crc = ~0U;
	while (size-- != 0) {
		crc ^= *bytes++;
		for (int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ (0x82f63b78U & -(crc & 1));
	}
	return ~crc;
}


Key
NameKey(const char* name)
{
	const char* start = name;
	uint32_t hash = 0;
	for (const char* p = name; ; p++) {
		if (*p == 0 || *p == '.' || *p == '-' || *p == '_' || *p == '~') {
			hash += CRC(start, p - start);
			if (*p == 0)
				break;
			start = p + 1;
		}
	}
	uint32_t crc = CRC(name, strlen(name));
	return (Key(hash | 0x80000000U) << 32)
		| ((crc ^ (crc << 16)) & 0xffff0000U) | 0x8000U;
}


static const uint8_t kTypeID[] = {
	0xd1, 0x9a, 0xbb, 0x5c, 0x2d, 0x86, 0xdc, 0x11,
	0xa9, 0x4d, 0x01, 0x30, 0x1b, 0xb8, 0xa9, 0xf5
};


status_t
ReadHeader(int fd, Key size, Header& header, unsigned& slot)
{
	Buffer block;
	if (!block.data)
		return B_NO_MEMORY;
	Header& h = *(Header*)block.data;
	bool found = false;
	for (unsigned i = 0; i < HAMMER2_NUM_VOLHDRS; i++) {
		Key offset = i * HAMMER2_ZONE_BYTES64;
		if (offset + kBlock > size)
			break;
		if (ReadAt(fd, offset, &h, sizeof(h)) != B_OK
			|| h.magic != HAMMER2_VOLUME_ID_HBO
			|| CRC(&h, 508) != h.icrc_sects[7]
			|| CRC(&h.sroot_blockset, 512) != h.icrc_sects[6]
			|| CRC(&h, kBlock - 4) != h.icrc_volheader)
			continue;
		if (!found || h.modify_tid > header.modify_tid) {
			header = h;
			slot = i;
			found = true;
		}
	}
	if (!found || memcmp(header.fstype.bytes, kTypeID, 16) != 0
		|| header.volu_size > size || header.volu_size < kMinSize
		|| (header.volu_size & HAMMER2_VOLUME_ALIGNMASK)
		|| header.allocator_beg >= header.volu_size
		|| header.allocator_beg < header.aux_end || header.modify_tid == ~Key(0))
		return B_BAD_DATA;
	if (header.version < 1 || header.version > 2 || header.volu_id != 0
		|| (header.version == 2 && (header.nvolumes != 1
			|| header.total_size != header.volu_size))
		|| header.volu_size > kMaxSize)
		return B_NOT_SUPPORTED;
	return B_OK;
}


static size_t
PhysicalSize(const Ref& ref)
{
	unsigned bits = ref.data_off & HAMMER2_OFF_MASK_RADIX;
	return bits >= 10 && bits <= 16 ? size_t(1) << bits : 0;
}


// Partial page writes and index comparisons frequently reread the last
// committed blocks. Cache the exact encoded bytes and verify as for disk I/O.
void
Volume::_Remember(const Ref& ref, const void* bytes, size_t length)
{
	if (!fRecent || ref.type != HAMMER2_BREF_TYPE_DATA
		|| HAMMER2_DEC_CHECK(ref.methods) != HAMMER2_CHECK_XXHASH64)
		return;
	unsigned i = fReplace++ % 16;
	fRecentRefs[i] = ref;
	fRecentRefs[i].key = 0;
	memcpy(fRecent + i * kBlock, bytes, length);
}


status_t
Volume::ReadBlock(const Ref& ref, void* buffer, size_t capacity)
{
	size_t bytes = PhysicalSize(ref);
	Key offset = ref.data_off & HAMMER2_OFF_MASK;
	if (bytes == 0 || bytes > capacity || offset > size - bytes
		|| (offset & (bytes - 1)) != 0)
		return B_BAD_DATA;
	if (offset >= fBatchBase && offset + bytes <= fBatchBase + fBatchSize)
		memcpy(buffer, fBatch + (offset - fBatchBase), bytes);
	else if (fWriting && offset >= fWriting->offset
		&& offset + bytes <= fWriting->offset + fWriting->length)
		memcpy(buffer, fWriting->data + (offset - fWriting->offset), bytes);
	else {
		const uint8_t* cached = NULL;
		if (fRecent && ref.type == HAMMER2_BREF_TYPE_DATA) {
			// Deduplication changes only the logical key of a shared block.
			Ref physical = ref;
			physical.key = 0;
			for (size_t i = 0; i < 16; i++) {
				if (!memcmp(&fRecentRefs[i], &physical, sizeof(Ref))) {
					cached = fRecent + i * kBlock;
					break;
				}
			}
		}
		if (cached)
			memcpy(buffer, cached, bytes);
		else {
			CHECK(ReadAt(fd, offset, buffer, bytes));
			_Remember(ref, buffer, bytes);
		}
	}
	switch (HAMMER2_DEC_CHECK(ref.methods)) {
		case HAMMER2_CHECK_NONE:
		case HAMMER2_CHECK_DISABLED:
			return B_OK;
		case HAMMER2_CHECK_ISCSI32:
		case HAMMER2_CHECK_FREEMAP:
			return CRC(buffer, bytes) == ref.check.iscsi32.value ? B_OK : B_BAD_DATA;
		case HAMMER2_CHECK_XXHASH64:
			return XXH64(buffer, bytes, kSeed) == ref.check.xxhash64.value
				? B_OK : B_BAD_DATA;
		default:
			return B_NOT_SUPPORTED;
	}
}


size_t
Refs::Find(Key key) const
{
	size_t low = 0, high = count;
	while (low < high) {
		size_t mid = low + (high - low) / 2;
		if (items[mid].key < key)
			low = mid + 1;
		else
			high = mid;
	}
	return low;
}


status_t
Refs::Insert(const Ref& ref)
{
	size_t index = Find(ref.key);
	if (index < count && items[index].key == ref.key)
		return B_FILE_EXISTS;
	if (count == capacity) {
		if (capacity > SIZE_MAX / sizeof(Ref) / 2)
			return B_NO_MEMORY;
		size_t next = capacity ? 2 * capacity : 4;
		Ref* grown = (Ref*)realloc(items, next * sizeof(Ref));
		if (!grown)
			return B_NO_MEMORY;
		capacity = next;
		items = grown;
	}
	memmove(items + index + 1, items + index, (count - index) * sizeof(Ref));
	items[index] = ref;
	count++;
	return B_OK;
}


void
Refs::Remove(size_t index)
{
	count--;
	memmove(items + index, items + index + 1, (count - index) * sizeof(Ref));
}


void
Refs::Trim()
{
	if (capacity <= 16 || count > capacity / 4)
		return;
	size_t next = count > 8 ? 2 * count : 16;
	Ref* smaller = (Ref*)realloc(items, next * sizeof(Ref));
	if (smaller) {
		items = smaller;
		capacity = next;
	}
}


Node::Node()
	:
	next(NULL),
	hashNext(NULL),
	pins(0),
	cache(NULL),
	dirty(false)
{
	memset(&inode, 0, sizeof(inode));
}


#ifndef HAMMER2_BOOT
void
Node::Changed()
{
	dirty = true;
	inode.meta.ctime = inode.meta.mtime = Now();
}


void
Node::Init(Key id, Key parent, const char* name, int type, int mode)
{
	hammer2_inode_meta& m = inode.meta;
	m.version = HAMMER2_INODE_VERSION_ONE;
	m.inum = id;
	m.iparent = parent;
	m.mode = mode & 07777;
	m.type = type;
	m.nlinks = 1;
	m.check_algo = HAMMER2_CHECK_XXHASH64;
	m.comp_algo = HAMMER2_COMP_LZ4;
	m.name_len = strlen(name);
	m.name_key = NameKey(name);
	memcpy(inode.filename, name, m.name_len);
	if (type != HAMMER2_OBJTYPE_DIRECTORY)
		m.op_flags = HAMMER2_OPFLAG_DIRECTDATA;
	Changed();
	m.btime = m.ctime;
}
#endif


Volume::Volume(int device, Key bytes)
	:
	fd(device),
	size(bytes),
	cursors(NULL),
	pending(false),
	readOnly(true),
	dirty(false),
	fSlot(0),
	fMark(1),
	fUsed(NULL),
	fBatch(NULL),
	fScratch(NULL),
	fRecent(NULL),
	fReplace(0),
	fBatchBase(0),
	fWriting(NULL),
	fRootOffset(0),
	fRecoveryEnd(0),
	fBatchSize(0),
	fNext(NULL),
	fLeaves(NULL),
	fPinned(NULL),
	fCursor(0),
	fVisits(0)
{
	memset(&stats, 0, sizeof(stats));
	memset(fChanged, 1, sizeof(fChanged));
	memset(fNodes, 0, sizeof(fNodes));
	memset(&header, 0, sizeof(header));
	memset(fDedup, 0, sizeof(fDedup));
}


Volume::~Volume()
{
	while (root.next) {
		Node* node = root.next;
		root.next = node->next;
		delete node;
	}
	free(fUsed);
	free(fBatch);
	free(fScratch);
	free(fRecent);
	free(fLeaves);
	free(fNext);
	free(fPinned);
}


status_t
Volume::_Collect(Node& node, const Ref* array, size_t count, int depth)
{
	if (depth > 16 || count > size / sizeof(Ref) - fVisits)
		return B_BAD_DATA;
	fVisits += count;
	for (size_t i = 0; i < count; i++) {
		const Ref& ref = array[i];
		if (ref.type == 0)
			continue;
		if (ref.type == HAMMER2_BREF_TYPE_INDIRECT) {
			size_t bytes = PhysicalSize(ref);
			if (bytes < HAMMER2_IND_BYTES_MIN || ref.keybits >= 64)
				return B_BAD_DATA;
			Buffer block(bytes);
			if (!block.data)
				return B_NO_MEMORY;
			CHECK(ReadBlock(ref, block.data, bytes));
			Ref chain = ref;
			chain.key = ref.data_off;
			CHECK(node.chains.Insert(chain));
			CHECK(_Collect(node, (Ref*)block.data, bytes / sizeof(Ref), depth + 1));
		} else {
			if (ref.type != HAMMER2_BREF_TYPE_INODE
				&& ref.type != HAMMER2_BREF_TYPE_DATA
				&& ref.type != HAMMER2_BREF_TYPE_DIRENT)
				return B_BAD_DATA;
			CHECK(node.refs.Insert(ref));
		}
	}
	return B_OK;
}


status_t
Volume::Load(const Ref& ref, Node& node)
{
	if (ref.type != HAMMER2_BREF_TYPE_INODE || PhysicalSize(ref) != sizeof(Inode))
		return B_BAD_DATA;
	CHECK(ReadBlock(ref, &node.inode, sizeof(Inode)));
	const hammer2_inode_meta& m = node.inode.meta;
	if (m.name_len > HAMMER2_INODE_MAXNAME || m.version != 1
		|| m.size > INT64_MAX || m.inum >= HAMMER2_DIRHASH_VISIBLE)
		return B_BAD_DATA;
	if (m.op_flags & HAMMER2_OPFLAG_DIRECTDATA)
		return m.size <= HAMMER2_EMBEDDED_BYTES && m.type != HAMMER2_OBJTYPE_DIRECTORY
			? B_OK : B_BAD_DATA;
	fVisits = 0;
	return _Collect(node, node.inode.u.blockset.blockref, HAMMER2_SET_COUNT, 0);
}


// Only Renku-formatted volumes advertise this short run of COW roots.
// Each record and everything it newly references fit in one write. Older
// extents remain allocated until the next native volume header is stable.
// Recovery selects a root directly, without replaying operations.
static const Key kRootMagic = 0x31544f4f52324852ULL; // RH2ROOT1
static const size_t kRootLimit = 256 * 1024;
static const unsigned kMaxRoots = 64;


struct RootRecord {
	Key checksum;
	Key magic;
	hammer2_uuid fsid;
	Key tid;
	Key length;
	Key parent;
	Ref root;
};


status_t
Volume::_RecoverRoots()
{
	Key hint[3];
	memcpy(hint, header.reserved00A0, sizeof(hint));
	if (hint[0] != kRootMagic || hint[1] != header.modify_tid)
		return B_OK;
	Key pos = hint[2];
	if (pos < header.allocator_beg || pos >= size || pos % kUnit)
		return B_OK;
	for (unsigned i = 0; i < kMaxRoots && pos < size; i++) {
		RootRecord record;
		CHECK(ReadAt(fd, pos, &record, sizeof(record)));
		const Ref& parent = header.sroot_blockset.blockref[0];
		if (record.parent != XXH64(&parent, sizeof(parent), kSeed)
			|| record.magic != kRootMagic || record.tid != header.modify_tid + 1
			|| memcmp(&record.fsid, &header.fsid, sizeof(record.fsid))
			|| record.length < HAMMER2_ALLOC_MIN || record.length > kRootLimit
			|| record.length % HAMMER2_ALLOC_MIN || record.length > size - pos
			|| record.root.type != HAMMER2_BREF_TYPE_INODE
			|| record.root.modify_tid != record.tid || record.tid == ~Key(0))
			break;
		Buffer data(record.length);
		if (!data.data)
			return B_NO_MEMORY;
		CHECK(ReadAt(fd, pos, data.data, record.length));
		if (memcmp(&record, data.data, sizeof(record))
			|| XXH64(data.data + sizeof(Key), record.length - sizeof(Key), kSeed)
				!= record.checksum)
			break;
		header.sroot_blockset.blockref[0] = record.root;
		header.modify_tid = record.tid;
		pos += (record.length + kUnit - 1) & ~Key(kUnit - 1);
		fRecoveryEnd = pos;
	}
	return B_OK;
}


status_t
Volume::Mount(const char* label, bool ro)
{
	CHECK(ReadHeader(fd, size, header, fSlot));
	size = header.volu_size;
	CHECK(_RecoverRoots());
	CHECK(Load(header.sroot_blockset.blockref[0], super));
	if (super.inode.meta.pfs_type != HAMMER2_PFSTYPE_SUPROOT)
		return B_BAD_DATA;
	size_t selected = super.refs.count;
	for (size_t i = 0; i < super.refs.count; i++) {
		Inode inode = {};
		const Ref& ref = super.refs.items[i];
		if (ref.type != HAMMER2_BREF_TYPE_INODE || PhysicalSize(ref) != sizeof(Inode))
			return B_NOT_SUPPORTED;
		CHECK(ReadBlock(ref, &inode, sizeof(inode)));
		if (inode.meta.name_len > 255)
			return B_BAD_DATA;
		if (label && *label) {
			if (inode.meta.name_len == strlen(label)
				&& memcmp(inode.filename, label, inode.meta.name_len) == 0) {
				selected = i;
				break;
			}
		} else if (inode.meta.pfs_subtype == 0) {
			if (selected == super.refs.count)
				selected = i;
			if (inode.meta.name_len == 4 && memcmp(inode.filename, "DATA", 4) == 0) {
				selected = i;
				break;
			}
		}
	}
	if (selected == super.refs.count)
		return B_ENTRY_NOT_FOUND;
	CHECK(Load(super.refs.items[selected], root));
	if (root.inode.meta.inum != 1 || root.inode.meta.type != HAMMER2_OBJTYPE_DIRECTORY
		|| root.inode.meta.name_key != super.refs.items[selected].key)
		return B_BAD_DATA;
	root.inode.filename[root.inode.meta.name_len] = 0;
	readOnly = ro || root.inode.meta.pfs_subtype != 0
		|| root.inode.meta.pfs_type != HAMMER2_PFSTYPE_MASTER;
#ifndef HAMMER2_BOOT
	if (!readOnly) {
		CHECK(_Map(false));
		if (fRecoveryEnd)
			dirty = true;
	}
#endif
	return B_OK;
}


#ifndef HAMMER2_BOOT
// Walk all PFS roots, including snapshots. A shared block stays allocated
// until no current root reaches it. Never follow media pointers recursively
// without bounding both depth and the total amount of work.
status_t
Volume::_Mark(const Ref& ref, int depth, bool checkData)
{
	if (!ref.type)
		return B_OK;
	if (depth > 24 || ++fVisits > size / 64)
		return B_BAD_DATA;
	if (ref.type == HAMMER2_BREF_TYPE_DIRENT) {
		unsigned length = ref.embed.dirent.namlen;
		if (length == 0 || length > 255)
			return B_BAD_DATA;
		if (length <= sizeof(ref.check.buf))
			return ref.data_off == 0 ? B_OK : B_BAD_DATA;
	}
	Key offset = ref.data_off & HAMMER2_OFF_MASK;
	size_t bytes = PhysicalSize(ref);
	if (!bytes || (offset & (bytes - 1)) || offset > size - bytes
		|| (offset % kGiB) < HAMMER2_ZONE_SEG || offset < header.aux_end)
		return B_BAD_DATA;
	for (size_t i = 0; i < bytes; i += kUnit)
		fUsed[(offset + i) / kUnit] |= fMark;
	if (ref.type == HAMMER2_BREF_TYPE_DATA || ref.type == HAMMER2_BREF_TYPE_DIRENT) {
		if (!checkData)
			return B_OK;
		Buffer block(bytes);
		if (!block.data)
			return B_NO_MEMORY;
		return ReadBlock(ref, block.data, bytes);
	}
	Buffer block(bytes);
	if (!block.data)
		return B_NO_MEMORY;
	CHECK(ReadBlock(ref, block.data, bytes));
	const Ref* refs;
	size_t count;
	if (ref.type == HAMMER2_BREF_TYPE_INODE && bytes == sizeof(Inode)) {
		const Inode* inode = (const Inode*)block.data;
		if (inode->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA)
			return inode->meta.size <= HAMMER2_EMBEDDED_BYTES ? B_OK : B_BAD_DATA;
		refs = inode->u.blockset.blockref;
		count = HAMMER2_SET_COUNT;
	} else if (ref.type == HAMMER2_BREF_TYPE_INDIRECT) {
		refs = (const Ref*)block.data;
		count = bytes / sizeof(Ref);
	} else
		return B_BAD_DATA;
	for (size_t i = 0; i < count; i++)
		CHECK(_Mark(refs[i], depth + 1, checkData));
	return B_OK;
}


status_t
Volume::_Map(bool checkData)
{
	uint8_t* previous = fUsed;
	fUsed = (uint8_t*)calloc(size / kUnit, 1);
	if (!fUsed) {
		fUsed = previous;
		return B_NO_MEMORY;
	}
	fVisits = 0;
	fMark = 1 << fSlot;
	for (Key i = 0; i < size; i += kUnit) {
		if (i < header.allocator_beg || i % kGiB < HAMMER2_ZONE_SEG)
			fUsed[i / kUnit] = 1;
	}
	for (unsigned i = 0; i < HAMMER2_SET_COUNT; i++) {
		status_t status = _Mark(header.sroot_blockset.blockref[i], 0, checkData);
		if (status != B_OK) {
			free(fUsed);
			fUsed = previous;
			return status;
		}
	}
	free(previous);
	// Native fsck walks every surviving volume header. Retain each slot's
	// reachable blocks until that slot has been safely replaced. A damaged
	// older copy must not prevent mounting a verified newer root.
	if (!readOnly) {
		Buffer block;
		if (!block.data)
			return B_NO_MEMORY;
		for (unsigned i = 0; i < HAMMER2_NUM_VOLHDRS; i++) {
			Key offset = i * HAMMER2_ZONE_BYTES64;
			Header& old = *(Header*)block.data;
			if ((i == fSlot && !fRecoveryEnd) || offset + kBlock > size
				|| ReadAt(fd, offset, &old, sizeof(old)) != B_OK
				|| old.magic != header.magic || old.volu_size != size
				|| memcmp(&old.fsid, &header.fsid, sizeof(old.fsid))
				|| CRC(&old, kBlock - 4) != old.icrc_volheader)
				continue;
			fMark = 1 << i;
			fVisits = 0;
			for (unsigned j = 0; j < HAMMER2_SET_COUNT; j++) {
				status_t status = _Mark(old.sroot_blockset.blockref[j], 0, false);
				if (status != B_OK && status != B_BAD_DATA)
					return status;
			}
		}
	}
	if (fRecoveryEnd) {
		for (Key pos = header.reserved00A0[2]; pos < fRecoveryEnd; pos += kUnit)
			fUsed[pos / kUnit] |= 0x80;
	}
	fMark = 1;
	memset(fDedup, 0, sizeof(fDedup));
	fCursor = 0;
	return B_OK;
}


// The mounted PFS is mutable. All other roots (including snapshots) are
// immutable while mounted. Record their allocation units once, separately
// from the working allocation map. Sub-unit sharing is conservative.
static const size_t kBatchSize = 1024 * 1024;
static const size_t kScratchSize = kBlock + kBlock / 2 + (1 << HAMMER2_LZ4_MEMORY_USAGE);


status_t
Volume::TrackMount()
{
	if (readOnly)
		return B_OK;
	fNext = (uint8_t*)malloc(size / kUnit);
	fPinned = (uint8_t*)calloc(size / kUnit, 1);
	// Reserve a separate suffix for the one immutable write in flight.
	fBatch = (uint8_t*)malloc(kBatchSize + kRootLimit);
	// The volume lock serializes data transforms. A logical block and
	// its compressed form coexist only until _Allocate copies the data.
	fScratch = (char*)malloc(kScratchSize);
	fRecent = (uint8_t*)malloc(16 * kBlock);
	memset(fRecentRefs, 0, sizeof(fRecentRefs));
	fLeaves = (Ref*)calloc(256, sizeof(Ref));
	if (!fNext || !fPinned || !fBatch || !fLeaves)
		return B_NO_MEMORY;
	const Ref& map = header.freemap_blockset.blockref[0];
	if (map.type == HAMMER2_BREF_TYPE_FREEMAP_NODE && map.keybits == 38)
		CHECK(ReadBlock(map, fLeaves, HAMMER2_FREEMAP_LEVELN_PSIZE));
	else if (map.type == HAMMER2_BREF_TYPE_FREEMAP_LEAF)
		memcpy(fLeaves, &header.freemap_blockset, sizeof(header.freemap_blockset));
	for (Key pos = 0; pos < size; pos += kUnit) {
		if (pos < header.allocator_beg || pos % kGiB < HAMMER2_ZONE_SEG)
			fPinned[pos / kUnit] = 1;
	}
	uint8_t* saved = fUsed;
	fUsed = fPinned;
	fVisits = 0;
	status_t result = B_OK;
	for (size_t i = 0; i < super.refs.count; i++) {
		if (super.refs.items[i].key == root.inode.meta.name_key)
			continue;
		result = _Mark(super.refs.items[i], 0, false);
		if (result != B_OK)
			break;
	}
	fUsed = saved;
	return result;
}


void
Volume::_Trace(const Ref& ref)
{
	if (!ref.data_off)
		return;
	Key pos = ref.data_off & HAMMER2_OFF_MASK;
	size_t bytes = PhysicalSize(ref);
	for (size_t i = 0; i < bytes; i += kUnit)
		fNext[(pos + i) / kUnit] = 1;
}


// LoadNodes has materialized the active PFS before saving the indexes.
// Mark the newly packed chains, file data, external names and open orphans.
// The allocator may not reuse any retired unit until both barriers succeed.
void
Volume::_TraceTree()
{
	memcpy(fNext, fPinned, size / kUnit);
	_Trace(header.sroot_blockset.blockref[0]);
	for (Node* cursor = cursors; cursor; cursor = cursor->next) {
		for (size_t i = 0; i < cursor->refs.count; i++)
			_Trace(cursor->refs.items[i]);
	}
	for (Node* node = &super; node; node = node == &super ? &root : node->next) {
		if (!node->inode.meta.nlinks && !node->pins)
			continue;
		for (size_t i = 0; i < node->chains.count; i++)
			_Trace(node->chains.items[i]);
		for (size_t i = 0; i < node->refs.count; i++)
			_Trace(node->refs.items[i]);
	}
	// Bit 7 is a provisional allocation, bits 0..3 identify header slots.
	// The current transaction has one byte (0 or 1) per allocation unit.
	Key slot = Key(1) << _NextSlot();
	Key mask = (15 ^ slot) * 0x0101010101010101ULL;
	for (size_t i = 0; i < size / kUnit; i += sizeof(Key)) {
		Key live, prior;
		memcpy(&live, fNext + i, sizeof(Key));
		memcpy(&prior, fUsed + i, sizeof(Key));
		live = live * slot | (prior & mask);
		memcpy(fNext + i, &live, sizeof(Key));
	}
}


void
Volume::Prune()
{
	root.refs.Trim();
	Node** link = &root.next;
	while (*link) {
		Node* node = *link;
		if (node->pins || node->inode.meta.nlinks || node->dirty) {
			node->refs.Trim();
			node->chains.Trim();
			link = &node->next;
			continue;
		}
		*link = node->next;
		Node** hash = &fNodes[node->inode.meta.inum % 1024];
		while (*hash != node)
			hash = &(*hash)->hashNext;
		*hash = node->hashNext;
		delete node;
	}
}


size_t
Volume::CacheSize() const
{
	size_t bytes = sizeof(*this) + (fPinned ? 3 : 1) * (size / kUnit);
	if (fScratch)
		bytes += kScratchSize;
	if (fRecent)
		bytes += 16 * kBlock;
	if (fBatch)
		bytes += kBatchSize + kRootLimit + 256 * sizeof(Ref);
	for (const Node* node = &super; node; node = node == &super ? &root : node->next) {
		if (node != &root && node != &super)
			bytes += sizeof(Node);
		bytes += (node->refs.capacity + node->chains.capacity) * sizeof(Ref);
	}
	return bytes;
}


status_t
Volume::_CheckMap(const Ref& ref, int depth)
{
	if (ref.type == 0)
		return B_OK;
	if (depth > 5 || PhysicalSize(ref) != HAMMER2_FREEMAP_LEVELN_PSIZE
		|| (ref.type != HAMMER2_BREF_TYPE_FREEMAP_NODE
			&& ref.type != HAMMER2_BREF_TYPE_FREEMAP_LEAF))
		return B_BAD_DATA;
	Buffer data(HAMMER2_FREEMAP_LEVELN_PSIZE);
	if (!data.data)
		return B_NO_MEMORY;
	CHECK(ReadBlock(ref, data.data, HAMMER2_FREEMAP_LEVELN_PSIZE));
	if (ref.type == HAMMER2_BREF_TYPE_FREEMAP_NODE) {
		const Ref* children = (const Ref*)data.data;
		for (unsigned i = 0; i < HAMMER2_FREEMAP_LEVELN_PSIZE / sizeof(Ref); i++) {
			if (children[i].type && children[i].keybits >= ref.keybits)
				return B_BAD_DATA;
			CHECK(_CheckMap(children[i], depth + 1));
		}
	} else {
		if (ref.keybits != 30 || ref.key >= size || ref.key % kGiB != 0)
			return B_BAD_DATA;
		const hammer2_bmap_data* maps = (const hammer2_bmap_data*)data.data;
		for (size_t j = 0; j < kGiB / kUnit; j++) {
			Key pos = ref.key + j * kUnit;
			if (pos >= size)
				break;
			if (pos < header.allocator_beg || pos % kGiB < HAMMER2_ZONE_SEG)
				continue;
			Key pair = maps[j / 256].bitmapq[j / 32 % 8] >> (2 * (j % 32));
			// An uncheckpointed run is newer than this native freemap.
			if (pos >= header.reserved00A0[2] && pos < fRecoveryEnd)
				continue;
			if ((fUsed[pos / kUnit] & (1 << fSlot)) && !(pair & 3))
				return B_BAD_DATA;
		}
	}
	return B_OK;
}


status_t
Volume::Check(bool reclaim)
{
	if (dirty || (reclaim && readOnly))
		return B_BAD_VALUE;
	CHECK(_Map(true));
	for (unsigned i = 0; i < HAMMER2_SET_COUNT; i++)
		CHECK(_CheckMap(header.freemap_blockset.blockref[i], 0));
	if (reclaim) {
		dirty = true;
		return Sync();
	}
	return B_OK;
}


status_t
Volume::_Drain()
{
	if (fBatchSize == 0)
		return B_OK;
	Key start = Now();
	CHECK(WriteAt(fd, fBatchBase, fBatch, fBatchSize));
	stats.writeTime += Now() - start;
	stats.writes++;
	fBatchSize = 0;
	fRootOffset = 0;
	return B_OK;
}


status_t
Volume::_Allocate(Ref& ref, const void* data, unsigned radix)
{
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	size_t bytes = size_t(1) << radix;
	size_t limit = size / kUnit;
	if (fRootOffset && !fBatchSize && fCursor < limit
		&& fCursor * kUnit == fRootOffset && !fUsed[fCursor]) {
		fBatchBase = fRootOffset;
		fBatchSize = HAMMER2_ALLOC_MIN;
		fUsed[fCursor++] = 0x80;
		fChanged[fBatchBase / kGiB] = true;
		memset(fBatch, 0, fBatchSize);
	}
	// Suballocate the remainder of the last reserved allocation unit.
	// Never append to a unit after it has been written to the device.
	Key end = fBatchBase + fBatchSize;
	Key pos = (end + bytes - 1) & ~(Key(bytes) - 1);
	bool tail = fBatchSize && pos + bytes <= fCursor * kUnit
		&& pos + bytes <= fBatchBase + kBatchSize;
	if (!tail) {
		size_t units = (bytes + kUnit - 1) / kUnit;
		size_t scanned = 0;
		size_t first = fCursor;
		for (; scanned < limit; scanned += units) {
			fCursor = ((fCursor + units - 1) & ~(units - 1)) % limit;
			size_t index = fCursor;
			fCursor += units;
			size_t i = 0;
			while (i < units && fUsed[index + i] == 0)
				i++;
			if (i != units)
				continue;
			pos = Key(index) * kUnit;
			if (fBatchSize && (pos != ((end + kUnit - 1) & ~Key(kUnit - 1))
				|| pos + bytes > fBatchBase + kBatchSize))
				CHECK(_Drain());
			memset(fUsed + index, 0x80, units);
			fChanged[pos / kGiB] = true;
			break;
		}
		if (scanned >= limit) {
			// The cursor is also the end of what the open batch has
			// reserved: the tail test above would take the units the
			// search has stepped over for its own, whoever they belong to.
			fCursor = first;
			return B_DEVICE_FULL;
		}
	}
	if (fBatch) {
		if (!fBatchSize)
			fBatchBase = pos;
		size_t offset = pos - fBatchBase;
		memset(fBatch + fBatchSize, 0, offset - fBatchSize);
		memcpy(fBatch + offset, data, bytes);
		fBatchSize = offset + bytes;
	} else
		CHECK(WriteAt(fd, pos, data, bytes));
	ref.data_off = pos | radix;
	ref.vradix = radix;
	ref.copyid = HAMMER2_COPYID_LOCAL;
	ref.methods = HAMMER2_ENC_CHECK(HAMMER2_CHECK_XXHASH64)
		| HAMMER2_DEC_COMP(ref.methods);
	ref.modify_tid = ref.mirror_tid = header.modify_tid + 1;
	ref.check.xxhash64.value = XXH64(data, bytes, kSeed);
	_Remember(ref, data, bytes);
	return B_OK;
}


// Split a sorted range on the highest differing bit. Each indirect block
// describes a disjoint aligned interval of keys, including sparse holes.
status_t
Volume::_Pack(Node& node, Ref* target, const Ref* refs, size_t count, int depth)
{
	if (depth > 16)
		return B_BAD_DATA;
	if (count <= (depth ? HAMMER2_IND_COUNT_NOM : HAMMER2_SET_COUNT)) {
		if (count)
			memcpy(target, refs, count * sizeof(Ref));
		return B_OK;
	}
	Key different = refs[0].key ^ refs[count - 1].key;
	if (different == 0)
		return B_BAD_DATA;
	unsigned bit = highest_bit(different);
	Key mask = ~Key(0) << bit;
	size_t split = 1;
	while (split < count && (refs[split].key & (Key(1) << bit)) == 0)
		split++;
	for (int side = 0; side < 2; side++) {
		const Ref* begin = refs + (side ? split : 0);
		size_t length = side ? count - split : split;
		if (length == 1) {
			target[side] = *begin;
			continue;
		}
		unsigned radix = length <= HAMMER2_IND_COUNT_MIN
			? HAMMER2_IND_RADIX_MIN : HAMMER2_IND_RADIX_NOM;
		Buffer block(1 << radix);
		if (!block.data)
			return B_NO_MEMORY;
		CHECK(_Pack(node, (Ref*)block.data, begin, length, depth + 1));
		Ref& ref = target[side];
		ref.type = HAMMER2_BREF_TYPE_INDIRECT;
		ref.key = begin->key & mask;
		ref.keybits = bit;
		ref.leaf_count = length > 65535 ? 65535 : length;
		CHECK(_Allocate(ref, block.data, radix));
		Ref chain = ref;
		chain.key = ref.data_off;
		CHECK(node.chains.Insert(chain));
	}
	return B_OK;
}


status_t
Volume::_Save(Node& node, Key key, Ref& ref)
{
	node.chains.count = 0;
	if (!(node.inode.meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA)) {
		memset(&node.inode.u, 0, sizeof(node.inode.u));
		CHECK(_Pack(node, node.inode.u.blockset.blockref, node.refs.items,
			node.refs.count, 0));
	}
	Ref result = {};
	result.key = key;
	result.type = HAMMER2_BREF_TYPE_INODE;
	if (node.inode.meta.op_flags & HAMMER2_OPFLAG_PFSROOT)
		result.flags = HAMMER2_BREF_FLAG_PFSROOT;
	CHECK(_Allocate(result, &node.inode, 10));
	ref = result;
	return B_OK;
}


status_t
Volume::_WriteMap()
{
	const size_t mapBytes = HAMMER2_FREEMAP_LEVELN_PSIZE;
	Buffer nodes(mapBytes), leaves(mapBytes);
	if (!nodes.data || !leaves.data)
		return B_NO_MEMORY;
	Ref* array = (Ref*)nodes.data;
	const Ref& prior = header.freemap_blockset.blockref[0];
	unsigned rotation = ((prior.data_off & HAMMER2_OFF_MASK) / kBlock
		/ HAMMER2_ZONE_FREEMAP_INC + 1) % HAMMER2_NFREEMAPS;
	Key base = (HAMMER2_ZONE_FREEMAP_00 + rotation * HAMMER2_ZONE_FREEMAP_INC)
		* kBlock;
	Key available = 0;
	for (Key zone = 0; zone < size; zone += kGiB) {
		memset(leaves.data, 0, mapBytes);
		hammer2_bmap_data* maps = (hammer2_bmap_data*)leaves.data;
		Ref& ref = array[zone / kGiB];
		size_t start = zone / kUnit;
		size_t count = (size - zone < kGiB ? size - zone : kGiB) / kUnit;
		if (fLeaves && !fChanged[zone / kGiB]
			&& !memcmp(fUsed + start, fNext + start, count)) {
			ref = fLeaves[zone / kGiB];
			available += ref.check.freemap.avail;
			continue;
		}
		for (size_t j = 0; j < kGiB / kUnit; j++) {
			Key pos = zone + j * kUnit;
			hammer2_bmap_data& map = maps[j / 256];
			if (pos >= size || (fNext ? fNext : fUsed)[pos / kUnit])
				map.bitmapq[j / 32 % 8] |= Key(3) << (2 * (j % 32));
			else {
				map.avail += kUnit;
				ref.check.freemap.avail += kUnit;
			}
		}
		available += ref.check.freemap.avail;
		ref.key = zone;
		ref.keybits = 30;
		ref.type = HAMMER2_BREF_TYPE_FREEMAP_LEAF;
		ref.methods = HAMMER2_ENC_CHECK(HAMMER2_CHECK_FREEMAP);
		ref.copyid = HAMMER2_COPYID_LOCAL;
		ref.vradix = 15;
		// An unchanged leaf can survive many header rotations.
		Key location = zone + base;
		if (fLeaves && fLeaves[zone / kGiB].data_off) {
			Key last = (fLeaves[zone / kGiB].data_off & HAMMER2_OFF_MASK) - zone;
			unsigned next = (last / kBlock / HAMMER2_ZONE_FREEMAP_INC + 1)
				% HAMMER2_NFREEMAPS;
			location = zone + (HAMMER2_ZONE_FREEMAP_00
				+ next * HAMMER2_ZONE_FREEMAP_INC) * kBlock;
		}
		ref.data_off = location | 15;
		ref.modify_tid = ref.mirror_tid = header.modify_tid + 1;
		ref.check.freemap.bigmask = ~0U;
		ref.check.freemap.icrc32 = CRC(leaves.data, mapBytes);
		CHECK(WriteAt(fd, location, leaves.data, mapBytes));
	}
	hammer2_blockset_t set = {};
	if (size <= 4 * kGiB)
		memcpy(&set, array, sizeof(set));
	else {
		Ref& ref = set.blockref[0];
		ref.type = HAMMER2_BREF_TYPE_FREEMAP_NODE;
		ref.keybits = 38;
		ref.methods = HAMMER2_ENC_CHECK(HAMMER2_CHECK_FREEMAP);
		ref.copyid = HAMMER2_COPYID_LOCAL;
		ref.vradix = 15;
		ref.data_off = (base + kBlock) | 15;
		ref.modify_tid = ref.mirror_tid = header.modify_tid + 1;
		ref.check.freemap.bigmask = ~0U;
		ref.check.freemap.avail = available;
		ref.check.freemap.icrc32 = CRC(nodes.data, mapBytes);
		CHECK(WriteAt(fd, base + kBlock, nodes.data, mapBytes));
	}
	if (fLeaves)
		memcpy(fLeaves, array, mapBytes);
	header.freemap_blockset = set;
	header.allocator_free = available;
	return B_OK;
}


unsigned
Volume::_NextSlot() const
{
	unsigned slots = (size + HAMMER2_ZONE_BYTES64 - 1) / HAMMER2_ZONE_BYTES64;
	if (slots > HAMMER2_NUM_VOLHDRS)
		slots = HAMMER2_NUM_VOLHDRS;
	return (fSlot + 1) % slots;
}


status_t
Volume::_Commit()
{
	CHECK(_Drain());
	Key start = Now();
	CHECK(_WriteMap());
	stats.mapTime += Now() - start;
	start = Now();
	CHECK(Barrier(fd));
	stats.barrierTime += Now() - start;
	start = Now();
	header.freemap_tid = ++header.modify_tid;
	if (header.reserved00A0[0] == kRootMagic) {
		header.reserved00A0[1] = header.modify_tid;
		header.reserved00A0[2] = fCursor * kUnit;
	}
	header.icrc_sects[6] = CRC(&header.sroot_blockset, 512);
	header.icrc_sects[7] = CRC(&header, 508);
	header.icrc_volheader = CRC(&header, kBlock - 4);
	fSlot = _NextSlot();
	CHECK(WriteAt(fd, fSlot * HAMMER2_ZONE_BYTES64, &header, sizeof(header)));
	stats.headerTime += Now() - start;
	start = Now();
	CHECK(Barrier(fd));
	stats.barrierTime += Now() - start;
	if (fBatch && header.reserved00A0[0] == kRootMagic)
		fRootOffset = fCursor * kUnit;
	fRecoveryEnd = 0;
	pending = false;
	memset(fChanged, 0, sizeof(fChanged));
	stats.commits++;
	return B_OK;
}


status_t
SealedWrite::Submit(int fd)
{
	Key start = Now();
	CHECK(WriteAt(fd, offset, data, length));
	writeTime = Now() - start;
	start = Now();
	CHECK(Barrier(fd));
	barrierTime = Now() - start;
	return B_OK;
}


void
Volume::CompleteWrite()
{
	stats.writes++;
	stats.writeTime += fWriting->writeTime;
	stats.barrierTime += fWriting->barrierTime;
	fWriting = NULL;
}


status_t
Volume::_SealRoot(Key parent, SealedWrite* batch)
{
	// Keep the final sector aligned on 4 KiB media. The containing
	// 16 KiB allocation unit is already reserved for this transaction.
	size_t aligned = (fBatchSize + 4095) & ~size_t(4095);
	memset(fBatch + fBatchSize, 0, aligned - fBatchSize);
	fBatchSize = aligned;
	RootRecord& record = *(RootRecord*)fBatch;
	record.magic = kRootMagic;
	record.fsid = header.fsid;
	record.tid = header.modify_tid + 1;
	record.length = fBatchSize;
	record.root = header.sroot_blockset.blockref[0];
	record.parent = parent;
	record.checksum = XXH64(fBatch + sizeof(Key), fBatchSize - sizeof(Key), kSeed);
	if (batch) {
		batch->data = fBatch + kBatchSize;
		memcpy(batch->data, fBatch, fBatchSize);
		batch->length = fBatchSize;
		batch->offset = fBatchBase;
		fWriting = batch;
		fBatchSize = 0;
	} else {
		CHECK(_Drain());
		Key start = Now();
		CHECK(Barrier(fd));
		stats.barrierTime += Now() - start;
	}
	header.modify_tid++;
	fRootOffset = fCursor * kUnit;
	pending = true;
	stats.commits++;
	return B_OK;
}


status_t
Volume::Sync(bool fileOnly, SealedWrite* batch)
{
	if (readOnly || (!dirty && (!pending || fileOnly)))
		return B_OK;
	for (Node* node = root.next; node; node = node->next) {
		if (!node->dirty)
			continue;
		Key id = node->inode.meta.inum;
		size_t i = root.refs.Find(id);
		bool exists = i < root.refs.count && root.refs.items[i].key == id;
		if (!node->inode.meta.nlinks) {
			if (exists)
				root.refs.Remove(i);
			continue;
		}
		Ref ref;
		CHECK(_Save(*node, id, ref));
		if (exists)
			root.refs.items[i] = ref;
		else
			CHECK(root.refs.Insert(ref));
	}
	Key key = root.inode.meta.name_key;
	Ref ref;
	CHECK(_Save(root, key, ref));
	size_t i = super.refs.Find(key);
	if (i < super.refs.count && super.refs.items[i].key == key)
		super.refs.items[i] = ref;
	else
		CHECK(super.refs.Insert(ref));
	Key parent = XXH64(&header.sroot_blockset.blockref[0], sizeof(Ref), kSeed);
	CHECK(_Save(super, 0, header.sroot_blockset.blockref[0]));
	if (fileOnly && fRootOffset && fBatchBase == fRootOffset
		&& fBatchSize && fBatchSize <= kRootLimit
		&& header.modify_tid - header.freemap_tid < kMaxRoots) {
		CHECK(_SealRoot(parent, batch));
	} else {
		if (fNext)
			_TraceTree();
		CHECK(_Commit());
		if (fNext) {
			uint8_t* old = fUsed;
			fUsed = fNext;
			fNext = old;
			memset(fDedup, 0, sizeof(fDedup));
		}
	}
	for (Node* node = &root; node; node = node->next)
		node->dirty = false;
	if (fNext)
		Prune();
	dirty = false;
	return B_OK;
}


status_t
Volume::Format(const char* label)
{
	size &= ~HAMMER2_VOLUME_ALIGNMASK64;
	if (size < kMinSize || size > kMaxSize || !label || !*label
		|| strlen(label) > 255 || strchr(label, '/'))
		return B_BAD_VALUE;
	header.magic = HAMMER2_VOLUME_ID_HBO;
	header.version = HAMMER2_VOL_VERSION_DEFAULT;
	header.nvolumes = 1;
	header.peer_type = 3;
	header.total_size = header.volu_size = size;
	header.boot_beg = HAMMER2_ZONE_SEG;
	header.aux_beg = header.boot_end = header.boot_beg + HAMMER2_BOOT_MIN_BYTES;
	header.allocator_beg = header.aux_end = header.aux_beg + HAMMER2_AUX_MIN_BYTES;
	header.allocator_size = size - header.allocator_beg
		- ((size - 1) / kGiB) * HAMMER2_ZONE_SEG;
	header.modify_tid = 15;
	header.reserved00A0[0] = kRootMagic;
	memset(header.volu_loff + 1, 0xff, sizeof(header.volu_loff) - sizeof(Key));
	memcpy(header.fstype.bytes, kTypeID, 16);
	CHECK(RandomID(header.fsid));
	super.Init(0, 0, "SUPROOT", HAMMER2_OBJTYPE_DIRECTORY, 0700);
	super.inode.meta.name_key = 0;
	super.inode.meta.pfs_type = HAMMER2_PFSTYPE_SUPROOT;
	super.inode.meta.nlinks = 2;
	CHECK(RandomID(super.inode.meta.pfs_fsid));
	CHECK(RandomID(super.inode.meta.pfs_clid));
	root.Init(1, 1, label, HAMMER2_OBJTYPE_DIRECTORY, 0755);
	root.inode.meta.pfs_type = HAMMER2_PFSTYPE_MASTER;
	root.inode.meta.op_flags = HAMMER2_OPFLAG_PFSROOT;
	root.inode.meta.pfs_inum = HAMMER2_INODE_START;
	CHECK(RandomID(root.inode.meta.pfs_fsid));
	CHECK(RandomID(root.inode.meta.pfs_clid));
	CHECK(_Map(false));
	readOnly = false;
	dirty = true;
	CHECK(Sync());
	for (unsigned i = 0; i < HAMMER2_NUM_VOLHDRS && i * HAMMER2_ZONE_BYTES64 < size; i++) {
		if (i != fSlot)
			CHECK(WriteAt(fd, i * HAMMER2_ZONE_BYTES64, &header, sizeof(header)));
	}
	return Barrier(fd);
}
#endif


void
Volume::_Cache(Node* node)
{
	size_t bucket = node->inode.meta.inum % 1024;
	node->hashNext = fNodes[bucket];
	fNodes[bucket] = node;
	node->next = root.next;
	root.next = node;
}


status_t
Volume::GetNode(Key id, Node*& node)
{
	if (!id || id >= HAMMER2_DIRHASH_VISIBLE)
		return B_ENTRY_NOT_FOUND;
	if (id == root.inode.meta.inum) {
		node = &root;
		return B_OK;
	}
	for (node = fNodes[id % 1024]; node; node = node->hashNext) {
		if (node->inode.meta.inum == id)
			return B_OK;
	}
	size_t i = root.refs.Find(id);
	if (i == root.refs.count || root.refs.items[i].key != id)
		return B_ENTRY_NOT_FOUND;
	node = new(std::nothrow) Node;
	if (!node)
		return B_NO_MEMORY;
	status_t result = Load(root.refs.items[i], *node);
	if (result != B_OK || node->inode.meta.inum != id) {
		delete node;
		node = NULL;
		return result == B_OK ? B_BAD_DATA : result;
	}
	_Cache(node);
	return B_OK;
}


#ifndef HAMMER2_BOOT
status_t
Volume::Directory(Node& owner, bool indices, bool create, Node*& dir)
{
	hammer2_inode_meta& m = owner.inode.meta;
	dir = NULL;
	if (m.reservedD8 != 0 && m.reservedD8 != kOwner)
		return B_NOT_SUPPORTED;
	unsigned word = indices ? 1 : 0;
	Key tag = indices ? kIndices : kAttributes;
	if (m.reservedD8 == kOwner && m.reservedE8[word]) {
		CHECK(GetNode(m.reservedE8[word], dir));
		const hammer2_inode_meta& d = dir->inode.meta;
		if (d.reservedD8 != tag || d.iparent != m.inum
			|| d.type != HAMMER2_OBJTYPE_DIRECTORY)
			return B_BAD_DATA;
		return B_OK;
	}
	if (!create)
		return B_ENTRY_NOT_FOUND;
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	if (m.reservedD8 == 0 && (m.reservedE8[0] || m.reservedE8[1] || m.reservedE8[2]))
		return B_NOT_SUPPORTED;
	Key id = root.inode.meta.pfs_inum;
	if (id < 2 || id >= HAMMER2_DIRHASH_VISIBLE - 1
		|| (root.refs.Find(id) < root.refs.count && root.refs.items[root.refs.Find(id)].key == id))
		return B_BAD_DATA;
	dir = new(std::nothrow) Node;
	if (!dir)
		return B_NO_MEMORY;
	dir->Init(id, m.inum, indices ? "indices" : "attributes",
		HAMMER2_OBJTYPE_DIRECTORY, 0700);
	dir->inode.meta.reservedD8 = tag;
	_Cache(dir);
	root.inode.meta.pfs_inum++;
	m.reservedD8 = kOwner;
	m.reservedE8[word] = id;
	owner.dirty = dirty = true;
	return B_OK;
}


status_t
Volume::Auxiliary(Node& dir, const char* name, Node*& node)
{
	size_t index;
	CHECK(Lookup(dir, name, index));
	CHECK(GetNode(dir.refs.items[index].embed.dirent.inum, node));
	const hammer2_inode_meta& m = node->inode.meta;
	Key tag = dir.inode.meta.reservedD8 == kIndices ? kIndex : kAttribute;
	if (m.reservedD8 != tag || m.iparent != dir.inode.meta.inum
		|| m.type != HAMMER2_OBJTYPE_REGFILE)
		return B_BAD_DATA;
	return B_OK;
}


status_t
Volume::DropAttributes(Node& owner)
{
	if (owner.inode.meta.reservedD8 != kOwner || !owner.inode.meta.reservedE8[0])
		return B_OK;
	Node* dir;
	CHECK(Directory(owner, false, false, dir));
	for (size_t i = 0; i < dir->refs.count; i++) {
		Node* value;
		CHECK(GetNode(dir->refs.items[i].embed.dirent.inum, value));
		if (value->inode.meta.reservedD8 != kAttribute
			|| value->inode.meta.iparent != dir->inode.meta.inum)
			return B_BAD_DATA;
	}
	for (size_t i = 0; i < dir->refs.count; i++) {
		Node* value;
		CHECK(GetNode(dir->refs.items[i].embed.dirent.inum, value));
		value->inode.meta.nlinks = 0;
		value->dirty = true;
	}
	dir->inode.meta.nlinks = 0;
	dir->dirty = dirty = true;
	return B_OK;
}
#endif


status_t
Volume::EntryName(const Ref& ref, char* buffer, bool metadata)
{
	size_t length = ref.embed.dirent.namlen;
	if (ref.type != HAMMER2_BREF_TYPE_DIRENT || !length || length > 255)
		return B_BAD_DATA;
	if (length <= sizeof(ref.check.buf))
		memcpy(buffer, ref.check.buf, length);
	else {
		Buffer name(HAMMER2_ALLOC_MIN);
		if (!name.data)
			return B_NO_MEMORY;
		CHECK(ReadBlock(ref, name.data, HAMMER2_ALLOC_MIN));
		memcpy(buffer, name.data, length);
	}
	buffer[length] = 0;
	return strlen(buffer) == length && (metadata || !strchr(buffer, '/'))
		? B_OK : B_BAD_DATA;
}


status_t
Volume::Lookup(Node& dir, const char* name, size_t& index)
{
	Key key = NameKey(name);
	index = dir.refs.Find(key);
	while (index < dir.refs.count
		&& (dir.refs.items[index].key & ~HAMMER2_DIRHASH_LOMASK) == key) {
		char found[256];
		CHECK(EntryName(dir.refs.items[index], found, dir.IsMetadataDir()));
		if (strcmp(found, name) == 0)
			return B_OK;
		index++;
	}
	return B_ENTRY_NOT_FOUND;
}


#ifndef HAMMER2_BOOT
status_t
Volume::Link(Node& dir, const char* name, Node& node)
{
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	size_t length = strlen(name);
	// Tracker uses names such as "_trk/qrylastchange" for private metadata.
	if (length == 0 || (!dir.IsMetadataDir() && strchr(name, '/'))
		|| !strcmp(name, ".") || !strcmp(name, ".."))
		return B_BAD_VALUE;
	if (length > 255)
		return B_NAME_TOO_LONG;
	size_t index;
	status_t found = Lookup(dir, name, index);
	if (found != B_ENTRY_NOT_FOUND)
		return found == B_OK ? B_FILE_EXISTS : found;
	Ref ref = {};
	ref.key = NameKey(name);
	index = dir.refs.Find(ref.key);
	while (index < dir.refs.count && dir.refs.items[index].key == ref.key) {
		if ((ref.key & HAMMER2_DIRHASH_LOMASK) == HAMMER2_DIRHASH_LOMASK)
			return B_DEVICE_FULL;
		ref.key++;
		index++;
	}
	ref.type = HAMMER2_BREF_TYPE_DIRENT;
	ref.copyid = HAMMER2_COPYID_LOCAL;
	ref.modify_tid = ref.mirror_tid = header.modify_tid + 1;
	ref.embed.dirent.inum = node.inode.meta.inum;
	ref.embed.dirent.type = node.inode.meta.type;
	ref.embed.dirent.namlen = length;
	if (length <= sizeof(ref.check.buf))
		memcpy(ref.check.buf, name, length);
	else {
		Buffer block(HAMMER2_ALLOC_MIN);
		if (!block.data)
			return B_NO_MEMORY;
		memcpy(block.data, name, length);
		CHECK(_Allocate(ref, block.data, 10));
	}
	CHECK(dir.refs.Insert(ref));
	node.inode.meta.nlinks++;
	node.dirty = dirty = true;
	dir.Changed();
	return B_OK;
}


status_t
Volume::Create(Node& dir, const char* name, int type, int mode, Node*& node)
{
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	if (strlen(name) > 255)
		return B_NAME_TOO_LONG;
	Key id = root.inode.meta.pfs_inum;
	if (id < 2 || id >= HAMMER2_DIRHASH_VISIBLE - 1
		|| (root.refs.Find(id) < root.refs.count
			&& root.refs.items[root.refs.Find(id)].key == id))
		return B_BAD_DATA;
	node = new(std::nothrow) Node;
	if (!node)
		return B_NO_MEMORY;
	node->Init(id, dir.inode.meta.inum, name, type, mode);
	node->inode.meta.nlinks = 0;
	node->inode.meta.comp_algo = dir.inode.meta.comp_algo;
	status_t result = Link(dir, name, *node);
	if (result != B_OK) {
		delete node;
		node = NULL;
		return result;
	}
	root.inode.meta.pfs_inum++;
	_Cache(node);
	return B_OK;
}
#endif


status_t
Volume::_ReadData(Node& node, Key offset, char* bytes)
{
	memset(bytes, 0, kBlock);
	if (node.inode.meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA) {
		if (offset == 0)
			memcpy(bytes, node.inode.u.data, node.inode.meta.size);
		return B_OK;
	}
	size_t i = node.refs.Find(offset);
	if (i == node.refs.count || node.refs.items[i].key != offset)
		return B_OK;
	const Ref& ref = node.refs.items[i];
	if (ref.type != HAMMER2_BREF_TYPE_DATA)
		return B_BAD_DATA;
	unsigned method = HAMMER2_DEC_COMP(ref.methods);
	if (method <= HAMMER2_COMP_AUTOZERO)
		return ReadBlock(ref, bytes, kBlock);
	size_t size = PhysicalSize(ref);
	Buffer input(size);
	if (!input.data)
		return B_NO_MEMORY;
	CHECK(ReadBlock(ref, input.data, size));
	if (method == HAMMER2_COMP_LZ4) {
		uint32_t length;
		memcpy(&length, input.data, sizeof(length));
		if (!length || length > size - 4)
			return B_BAD_DATA;
		int decoded = LZ4_decompress_safe(input.data + 4, bytes, length, kBlock);
		if (decoded <= 0)
			return B_BAD_DATA;
		memset(bytes + decoded, 0, kBlock - decoded);
		return B_OK;
	}
	if (method == HAMMER2_COMP_ZLIB) {
		uLongf length = kBlock;
		return uncompress((Bytef*)bytes, &length, (Bytef*)input.data, size)
			== Z_OK ? B_OK : B_BAD_DATA;
	}
	return B_NOT_SUPPORTED;
}


#ifndef HAMMER2_BOOT
status_t
Volume::_WriteData(Node& node, Key offset, char* bytes)
{
	size_t i = node.refs.Find(offset);
	bool exists = i < node.refs.count && node.refs.items[i].key == offset;
	if (bytes[0] == 0 && memcmp(bytes, bytes + 1, kBlock - 1) == 0) {
		if (exists)
			node.refs.Remove(i);
		return B_OK;
	}
	Ref ref = {};
	ref.type = HAMMER2_BREF_TYPE_DATA;
	ref.key = offset;
	ref.keybits = HAMMER2_PBUFRADIX;
	Buffer packed(kBlock / 2, fScratch ? fScratch + kBlock : NULL);
	unsigned method = node.inode.meta.comp_algo & 15;
	unsigned radix = HAMMER2_PBUFRADIX;
	size_t length = 0;
	if (packed.data && method == HAMMER2_COMP_LZ4) {
		uint32_t n = fScratch
			? LZ4_compress64k_heap_limitedOutput(packed.data + kBlock / 2,
				bytes, packed.data + 4, kBlock, kBlock / 2 - 8)
			: LZ4_compress_limitedOutput(bytes, packed.data + 4, kBlock,
				kBlock / 2 - 8);
		if (n) {
			memcpy(packed.data, &n, 4);
			length = n + 4;
		}
	} else if (packed.data && method == HAMMER2_COMP_ZLIB) {
		uLongf n = kBlock / 2;
		if (compress2((Bytef*)packed.data, &n, (Bytef*)bytes, kBlock, 6) == Z_OK)
			length = n;
	}
	if (length) {
		radix = 10;
		while ((size_t(1) << radix) < length)
			radix++;
		memset(packed.data + length, 0, (size_t(1) << radix) - length);
		ref.methods = method;
		bytes = packed.data;
	}
	size_t physical = size_t(1) << radix;
	Key hash = XXH64(bytes, physical, kSeed);
	Ref& match = fDedup[hash % 64];
	bool shared = false;
	if (match.type && match.check.xxhash64.value == hash
		&& PhysicalSize(match) == physical
		&& HAMMER2_DEC_COMP(match.methods) == ref.methods) {
		Buffer compare(physical);
		if (compare.data && ReadBlock(match, compare.data, physical) == B_OK
			&& memcmp(bytes, compare.data, physical) == 0) {
			ref = match;
			ref.key = offset;
			shared = true;
		}
	}
	if (!shared) {
		CHECK(_Allocate(ref, bytes, radix));
		match = ref;
	}
	if (exists)
		node.refs.items[i] = ref;
	else
		CHECK(node.refs.Insert(ref));
	return B_OK;
}
#endif


status_t
Volume::Read(Node& node, Key pos, void* buffer, size_t& length)
{
	size_t wanted = length;
	length = 0;
	if (pos >= node.inode.meta.size || !wanted)
		return B_OK;
	if (wanted > node.inode.meta.size - pos)
		wanted = node.inode.meta.size - pos;
	if (node.inode.meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA) {
		memcpy(buffer, node.inode.u.data + pos, wanted);
		length = wanted;
		return B_OK;
	}
	Buffer block(kBlock, fScratch);
	if (!block.data)
		return B_NO_MEMORY;
	while (length < wanted) {
		size_t start = pos % kBlock;
		size_t n = kBlock - start;
		if (n > wanted - length)
			n = wanted - length;
		CHECK(_ReadData(node, pos - start, block.data));
		memcpy((char*)buffer + length, block.data + start, n);
		pos += n;
		length += n;
	}
	return B_OK;
}


#ifndef HAMMER2_BOOT
status_t
Volume::Resize(Node& node, Key size)
{
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	hammer2_inode_meta& m = node.inode.meta;
	if (size > INT64_MAX || m.type == HAMMER2_OBJTYPE_DIRECTORY)
		return B_BAD_VALUE;
	if (m.op_flags & HAMMER2_OPFLAG_DIRECTDATA) {
		if (size > HAMMER2_EMBEDDED_BYTES) {
			if (m.size) {
				Buffer block;
				if (!block.data)
					return B_NO_MEMORY;
				memcpy(block.data, node.inode.u.data, m.size);
				CHECK(_WriteData(node, 0, block.data));
			}
			m.op_flags &= ~HAMMER2_OPFLAG_DIRECTDATA;
			memset(&node.inode.u, 0, sizeof(node.inode.u));
		} else if (size != m.size) {
			Key start = size < m.size ? size : m.size;
			memset(node.inode.u.data + start, 0, HAMMER2_EMBEDDED_BYTES - start);
		}
	} else if (size < m.size) {
		size_t tail = size % kBlock;
		if (tail) {
			Buffer block;
			if (!block.data)
				return B_NO_MEMORY;
			CHECK(_ReadData(node, size - tail, block.data));
			memset(block.data + tail, 0, kBlock - tail);
			CHECK(_WriteData(node, size - tail, block.data));
		}
		node.refs.count = node.refs.Find((size + kBlock - 1) & ~Key(kBlock - 1));
	}
	m.size = size;
	dirty = true;
	node.Changed();
	return B_OK;
}


status_t
Volume::Write(Node& node, Key pos, const void* buffer, size_t& length)
{
	size_t wanted = length;
	length = 0;
	if (readOnly)
		return B_READ_ONLY_DEVICE;
	if (pos > INT64_MAX || wanted > INT64_MAX - pos
		|| node.inode.meta.type == HAMMER2_OBJTYPE_DIRECTORY)
		return B_BAD_VALUE;
	if (!wanted)
		return B_OK;
	hammer2_inode_meta& m = node.inode.meta;
	if (m.op_flags & HAMMER2_OPFLAG_DIRECTDATA) {
		if (pos + wanted <= HAMMER2_EMBEDDED_BYTES) {
			if (pos + wanted > m.size)
				CHECK(Resize(node, pos + wanted));
			memcpy(node.inode.u.data + pos, buffer, wanted);
			length = wanted;
			dirty = true;
			node.Changed();
			return B_OK;
		}
		Key oldSize = m.size;
		CHECK(Resize(node, pos + wanted));
		m.size = oldSize;
	}
	Buffer block(kBlock, fScratch);
	if (!block.data)
		return B_NO_MEMORY;
	while (length < wanted) {
		size_t start = pos % kBlock;
		size_t n = kBlock - start;
		if (n > wanted - length)
			n = wanted - length;
		if (n != kBlock)
			CHECK(_ReadData(node, pos - start, block.data));
		memcpy(block.data + start, (const char*)buffer + length, n);
		CHECK(_WriteData(node, pos - start, block.data));
		pos += n;
		length += n;
		if (m.size < pos)
			m.size = pos;
		node.Changed();
		dirty = true;
	}
	return B_OK;
}


status_t
Volume::Snapshot(const char* name, bool rollback)
{
	if (readOnly || dirty || root.next || !*name || strlen(name) > 255
		|| strchr(name, '/'))
		return B_BAD_VALUE;
	Key key = NameKey(name);
	size_t index = super.refs.Find(key);
	bool found = index < super.refs.count && super.refs.items[index].key == key;
	if (!rollback && found)
		return B_FILE_EXISTS;
	Node copy;
	if (rollback) {
		if (!found)
			return B_ENTRY_NOT_FOUND;
		CHECK(Load(super.refs.items[index], copy));
		if (copy.inode.meta.pfs_subtype != HAMMER2_PFSSUBTYPE_SNAPSHOT
			|| copy.inode.meta.name_len != strlen(name)
			|| memcmp(copy.inode.filename, name, strlen(name)) != 0)
			return B_BAD_VALUE;
		root.inode.u = copy.inode.u;
		root.inode.meta.pfs_inum = copy.inode.meta.pfs_inum;
		root.inode.meta.reservedD8 = copy.inode.meta.reservedD8;
		memcpy(root.inode.meta.reservedE8, copy.inode.meta.reservedE8,
			sizeof(root.inode.meta.reservedE8));
		root.refs.count = 0;
		for (size_t i = 0; i < copy.refs.count; i++)
			CHECK(root.refs.Insert(copy.refs.items[i]));
	} else {
		copy.inode = root.inode;
		copy.inode.meta.name_key = key;
		copy.inode.meta.name_len = strlen(name);
		memset(copy.inode.filename, 0, sizeof(copy.inode.filename));
		memcpy(copy.inode.filename, name, strlen(name));
		copy.inode.meta.pfs_subtype = HAMMER2_PFSSUBTYPE_SNAPSHOT;
		CHECK(RandomID(copy.inode.meta.pfs_fsid));
		CHECK(RandomID(copy.inode.meta.pfs_clid));
		Ref ref = {};
		ref.key = key;
		ref.flags = HAMMER2_BREF_FLAG_PFSROOT;
		ref.type = HAMMER2_BREF_TYPE_INODE;
		CHECK(_Allocate(ref, &copy.inode, 10));
		CHECK(super.refs.Insert(ref));
	}
	root.inode.meta.pfs_lsnap_tid = header.modify_tid + 1;
	dirty = true;
	return Sync();
}
#endif


} // namespace Hammer2

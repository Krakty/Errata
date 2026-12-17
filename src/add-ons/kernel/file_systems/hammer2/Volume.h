// SPDX-License-Identifier: MIT
#ifndef RENKU_HAMMER2_VOLUME_H
#define RENKU_HAMMER2_VOLUME_H


#include <new>
#include <stdlib.h>
#include <string.h>

#ifdef FS_SHELL
#	include "fssh_api_wrapper.h"
#else
#	include <fcntl.h>
#	include <unistd.h>
#	ifdef __HAIKU__
#		include <Drivers.h>
#		include <OS.h>
#		include <SupportDefs.h>
#	else
#		include <errno.h>
#		include <sys/time.h>
typedef int status_t;
enum {
	B_OK = 0, B_IO_ERROR = -EIO, B_BAD_DATA = -EBADMSG,
	B_NO_MEMORY = -ENOMEM, B_BAD_VALUE = -EINVAL,
	B_DEVICE_FULL = -ENOSPC, B_NOT_SUPPORTED = -ENOTSUP,
	B_ENTRY_NOT_FOUND = -ENOENT, B_FILE_EXISTS = -EEXIST,
	B_READ_ONLY_DEVICE = -EROFS, B_NAME_TOO_LONG = -ENAMETOOLONG
};
#	endif
#endif

#include "hammer2_disk.h"

namespace Hammer2 {

typedef hammer2_blockref Ref;
typedef hammer2_inode_data Inode;
typedef hammer2_volume_data Header;
typedef uint64_t Key;

#define HAMMER2_MEDIA_LAYOUT_OK (sizeof(Ref) == 128 && sizeof(Inode) == 1024 \
	&& sizeof(Header) == 65536 && sizeof(hammer2_bmap_data) == 128)
#if __cplusplus >= 201103L
static_assert(HAMMER2_MEDIA_LAYOUT_OK, "HAMMER2 media layout");
#else
	// gcc 2, which builds the x86_gcc2 command line tools, has no
	// static_assert: an array of negative size fails the same way
typedef char HammerMediaLayoutCheck[HAMMER2_MEDIA_LAYOUT_OK ? 1 : -1];
#endif
#undef HAMMER2_MEDIA_LAYOUT_OK

const size_t kBlock = HAMMER2_PBUFSIZE;
const size_t kUnit = HAMMER2_FREEMAP_BLOCK_SIZE;
const Key kGiB = 1ULL << 30;
const Key kMaxSize = 256 * kGiB;
const Key kMinSize = 32 * 1024 * 1024;
const Key kSeed = 0x4d617474446c6c6eULL;

struct Counters {
	Key commits, writes, writeTime, mapTime, barrierTime, headerTime;
	Key indexTime, pageHits, pageMisses, cacheBytes, nodes, requests;
};


Key Now();
Key NameKey(const char* name);
status_t RandomID(hammer2_uuid& id);
status_t ReadHeader(int fd, Key size, Header& header, unsigned& slot);


struct Refs {
	Refs() : items(NULL), count(0), capacity(0) {}
	~Refs() { free(items); }

	size_t Find(Key key) const;
	status_t Insert(const Ref& ref);
	void Remove(size_t index);
	void Trim();

	Ref* items;
	size_t count;
	size_t capacity;

private:
	Refs(const Refs&);
	Refs& operator=(const Refs&);
};


// The tag identifies the interpretation of the reserved inode words.
// No user-visible directory entry points to these auxiliary directories.
const Key kOwner = 0x52454e4b554f5301ULL;
const Key kAttributes = kOwner + 1;
const Key kAttribute = kOwner + 2;
const Key kIndices = kOwner + 3;
const Key kIndex = kOwner + 4;

struct Node {
	Node();
	void Init(Key id, Key parent, const char* name, int type, int mode);
	void Changed();
	bool IsMetadataDir() const
	{
		return inode.meta.reservedD8 == kAttributes || inode.meta.reservedD8 == kIndices;
	}

	Inode inode;
	Refs refs;
	Refs chains;
	Node* next;
	Node* hashNext;
	unsigned pins;
	void* cache;
	bool dirty;
};


struct SealedWrite {
	SealedWrite() : data(NULL), length(0), offset(0), writeTime(0), barrierTime(0) {}

	status_t Submit(int fd);

	uint8_t* data; // Belongs to the volume until CompleteWrite().
	size_t length;
	Key offset;
	Key writeTime;
	Key barrierTime;
};


class Volume {
public:
	Volume(int fd, Key size);
	~Volume();

	status_t Format(const char* label);
	status_t Mount(const char* label, bool readOnly);
	status_t Sync(bool fileOnly = false, SealedWrite* batch = NULL);
	bool Writing() const { return fWriting != NULL; }
	void CompleteWrite();
	status_t TrackMount();
	void Prune();
	size_t CacheSize() const;
	status_t Check(bool reclaim);
	status_t Snapshot(const char* name, bool rollback);
	status_t GetNode(Key id, Node*& node);
	status_t Directory(Node& owner, bool indices, bool create, Node*& dir);
	status_t Auxiliary(Node& dir, const char* name, Node*& node);
	status_t DropAttributes(Node& owner);
	status_t EntryName(const Ref& ref, char* buffer, bool metadata = false);
	status_t Lookup(Node& dir, const char* name, size_t& index);
	status_t Link(Node& dir, const char* name, Node& node);
	status_t Create(Node& dir, const char* name, int type, int mode, Node*& node);
	status_t Read(Node& node, Key pos, void* buffer, size_t& length);
	status_t Write(Node& node, Key pos, const void* buffer, size_t& length);
	status_t Resize(Node& node, Key size);
	status_t Load(const Ref& ref, Node& node);
	status_t ReadBlock(const Ref& ref, void* buffer, size_t capacity);

	int fd;
	Key size;
	Header header;
	Node super;
	Node root;
	Node* cursors;
	Counters stats;
	bool pending;
	bool readOnly;
	bool dirty;

private:
	void _Remember(const Ref& ref, const void* bytes, size_t size);
	status_t _RecoverRoots();
	status_t _SealRoot(Key parent, SealedWrite* batch);
	unsigned _NextSlot() const;
	status_t _Drain();
	void _Cache(Node* node);
	void _Trace(const Ref& ref);
	void _TraceTree();
	status_t _Collect(Node& node, const Ref* array, size_t count, int depth);
	status_t _Pack(Node& node, Ref* target, const Ref* refs, size_t count, int depth);
	status_t _Save(Node& node, Key key, Ref& ref);
	status_t _Allocate(Ref& ref, const void* data, unsigned radix);
	status_t _Mark(const Ref& ref, int depth, bool checkData);
	status_t _Map(bool checkData);
	status_t _CheckMap(const Ref& ref, int depth);
	status_t _WriteMap();
	status_t _Commit();
	status_t _ReadData(Node& node, Key offset, char* bytes);
	status_t _WriteData(Node& node, Key offset, char* bytes);

	unsigned fSlot;
	uint8_t fMark;
	uint8_t* fUsed;
	uint8_t* fBatch;
	char* fScratch;
	uint8_t* fRecent;
	Ref fRecentRefs[16];
	unsigned fReplace;
	Key fBatchBase;
	SealedWrite* fWriting;
	Key fRootOffset;
	Key fRecoveryEnd;
	size_t fBatchSize;
	uint8_t* fNext;
	Ref* fLeaves;
	bool fChanged[256];
	uint8_t* fPinned;
	Node* fNodes[1024];
	size_t fCursor;
	Key fVisits;
	Ref fDedup[64];
};

} // namespace Hammer2
#endif

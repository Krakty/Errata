// SPDX-License-Identifier: MIT
// Host test. Run in an empty scratch directory, with the device path as argv[1].
#include "Volume.h"

#include <assert.h>
#include <stdio.h>

using namespace Hammer2;


static char sData[2 * kBlock];
static char sRead[sizeof(sData)];


// Exercise the same mount and sync paths after an interrupted small fsync.
// A torn final write must leave every earlier acknowledged root readable.
static void
CheckRoots(int fd, Key size)
{
	Key second = 0, id;
	{
		Volume writer(fd, size);
		assert(writer.Format("DATA") == B_OK);
		assert(writer.TrackMount() == B_OK);
		Node* file;
		assert(writer.Create(writer.root, "record", HAMMER2_OBJTYPE_REGFILE,
			0644, file) == B_OK);
		id = file->inode.meta.inum;
		assert(writer.Sync() == B_OK);
		for (int i = 1; i <= 2; i++) {
			memset(sData, i, 4096);
			size_t bytes = 4096;
			assert(writer.Write(*file, 0, sData, bytes) == B_OK && bytes == 4096);
			SealedWrite batch;
			assert(writer.Sync(true, &batch) == B_OK && writer.pending);
			assert(writer.Writing() && batch.length > HAMMER2_ALLOC_MIN);
			assert(writer.Read(*file, 0, sRead, bytes) == B_OK && bytes == 4096);
			assert(memcmp(sData, sRead, bytes) == 0);
			assert(batch.Submit(fd) == B_OK);
			writer.CompleteWrite();
			second = batch.offset;
		}
	}
	for (int generation = 2; generation >= 1; generation--) {
		Volume reader(fd, size);
		assert(reader.Mount("DATA", true) == B_OK);
		assert(reader.Check(false) == B_OK);
		Node* file;
		assert(reader.GetNode(id, file) == B_OK);
		size_t bytes = 4096;
		assert(reader.Read(*file, 0, sRead, bytes) == B_OK && bytes == 4096);
		memset(sData, generation, bytes);
		assert(memcmp(sData, sRead, bytes) == 0);
		if (generation == 2) {
			char byte;
			assert(pread(fd, &byte, 1, second + HAMMER2_ALLOC_MIN) == 1);
			byte ^= 1;
			assert(pwrite(fd, &byte, 1, second + HAMMER2_ALLOC_MIN) == 1);
		}
	}
	puts("verified sealed roots and fallback from a torn final record");
}


static Key sRandom = 0x9e3779b97f4a7c15ULL;


// A 64 KiB block that is stored in 64 KiB, 16 KiB or 1 KiB.
static void
Fill(char* block, size_t random, Key tag)
{
	for (size_t i = 0; i < kBlock; i += 8) {
		Key value = tag;
		if (i < random) {
			sRandom ^= sRandom << 13;
			sRandom ^= sRandom >> 7;
			sRandom ^= sRandom << 17;
			value = sRandom;
		}
		memcpy(block + i, &value, 8);
	}
}


static Key
Unit(const Node& file, size_t index)
{
	assert(index < file.refs.count);
	return (file.refs.items[index].data_off & HAMMER2_OFF_MASK) / kUnit;
}


// An allocation that finds no room must leave the allocator as it was. The
// search used to leave its cursor behind the units it had stepped over,
// and the cursor also marks the end of what the open batch has reserved:
// the next small blocks went into those units, whoever they belonged to.
static void
CheckFull(const char* path)
{
	const Key size = kMinSize;
	const size_t kSmall = 40;
	int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	assert(fd >= 0 && ftruncate(fd, size) == 0);
	static char block[kBlock];
	static char kept[2048][24];
	Key keptID, smallID;
	size_t keptCount = 0, smallBase = 0;
	{
		Volume volume(fd, size);
		assert(volume.Format("DATA") == B_OK && volume.TrackMount() == B_OK);
		Node* keep;
		Node* drop;
		Node* pad;
		Node* small;
		assert(volume.Create(volume.root, "keep", HAMMER2_OBJTYPE_REGFILE, 0644,
			keep) == B_OK);
		assert(volume.Create(volume.root, "drop", HAMMER2_OBJTYPE_REGFILE, 0644,
			drop) == B_OK);
		assert(volume.Create(volume.root, "pad", HAMMER2_OBJTYPE_REGFILE, 0644,
			pad) == B_OK);
		assert(volume.Create(volume.root, "small", HAMMER2_OBJTYPE_REGFILE, 0644,
			small) == B_OK);
		keptID = keep->inode.meta.inum;
		smallID = small->inode.meta.inum;

		// One allocation unit per block, one after another: every unit at
		// a multiple of four belongs to "drop", the three behind it to
		// "keep". Leave room at the end for the commits.
		Key first = 0, next = 0, end = size / kUnit - 96;
		size_t dropped = 0;
		for (;;) {
			bool toDrop = keptCount != 0 && next % 4 == 0;
			Node* file = toDrop ? drop : keep;
			size_t index = toDrop ? dropped : keptCount;
			Fill(block, 12 * 1024, 0);
			size_t bytes = kBlock;
			assert(volume.Write(*file, index * Key(kBlock), block, bytes) == B_OK);
			Key unit = Unit(*file, index);
			assert((file->refs.items[index].data_off & HAMMER2_OFF_MASK_RADIX) == 14);
			if (keptCount == 0)
				first = unit;
			else
				assert(unit == next);
			next = unit + 1;
			if (toDrop)
				dropped++;
			else
				memcpy(kept[keptCount++], block, sizeof(kept[0]));
			if (next >= end && next % 4 == 0)
				break;
		}
		assert(volume.Sync() == B_OK);
		assert(volume.Resize(*drop, 0) == B_OK);
		assert(volume.Sync() == B_OK);

		// Take every run of four free units that is left.
		for (size_t i = 0; ; i++) {
			Fill(block, kBlock, 0);
			size_t bytes = kBlock;
			status_t status = volume.Write(*pad, i * Key(kBlock), block, bytes);
			if (status == B_DEVICE_FULL)
				break;
			assert(status == B_OK && i < 64);
		}

		// Open a batch in a unit "drop" has left, between units of "keep".
		for (;; smallBase++) {
			assert(smallBase < 2048);
			Fill(block, 0, smallBase + 1);
			size_t bytes = kBlock;
			assert(volume.Write(*small, smallBase * Key(kBlock), block, bytes)
				== B_OK);
			Key unit = Unit(*small, smallBase);
			if (unit >= first && unit < next && unit % 4 == 0)
				break;
		}
		// No four units in a row are free.
		Fill(block, kBlock, 0);
		size_t bytes = kBlock;
		Key padBlocks = pad->refs.count;
		assert(volume.Write(*pad, padBlocks * kBlock, block, bytes)
			== B_DEVICE_FULL);
		// More small blocks than the rest of the unit holds.
		for (size_t i = 1; i <= kSmall; i++) {
			Fill(block, 0, smallBase + i + 1);
			bytes = kBlock;
			assert(volume.Write(*small, (smallBase + i) * Key(kBlock), block,
				bytes) == B_OK);
		}
		assert(volume.Sync() == B_OK);
	}
	Volume volume(fd, size);
	assert(volume.Mount("DATA", true) == B_OK);
	assert(volume.Check(false) == B_OK);
	Node* file;
	assert(volume.GetNode(keptID, file) == B_OK);
	for (size_t i = 0; i < keptCount; i++) {
		size_t bytes = kBlock;
		assert(volume.Read(*file, i * Key(kBlock), block, bytes) == B_OK);
		assert(bytes == kBlock && memcmp(block, kept[i], sizeof(kept[0])) == 0);
	}
	assert(volume.GetNode(smallID, file) == B_OK);
	for (size_t i = 0; i <= smallBase + kSmall; i++) {
		size_t bytes = kBlock;
		Fill(sData, 0, i + 1);
		assert(volume.Read(*file, i * Key(kBlock), block, bytes) == B_OK);
		assert(bytes == kBlock && memcmp(block, sData, kBlock) == 0);
	}
	close(fd);
	puts("a failed allocation left the open batch and its neighbours alone");
}


int
main(int argc, char** argv)
{
	assert(argc == 2);
	{
		char path[1024];
		snprintf(path, sizeof(path), "%s.full", argv[1]);
		CheckFull(path);
	}
	int fd = open(argv[1], O_CREAT | O_EXCL | O_RDWR, 0600);
	assert(fd >= 0);
	const Key size = 5 * kGiB;
	assert(ftruncate(fd, size) == 0);
	memset(sData, 0x75, sizeof(sData));
	Key corrupt = 0;
	{
		Volume volume(fd, size);
		assert(volume.Format("DATA") == B_OK);
		for (int method = 2; method <= 3; method++) {
			Node* file;
			assert(volume.Create(volume.root, method == 2 ? "lz4" : "zlib",
				HAMMER2_OBJTYPE_REGFILE, 0644, file) == B_OK);
			file->inode.meta.comp_algo = method;
			size_t bytes = sizeof(sData);
			assert(volume.Write(*file, 0, sData, bytes) == B_OK);
			assert(bytes == sizeof(sData) && file->refs.count == 2);
			Ref* refs = file->refs.items;
			assert(HAMMER2_DEC_COMP(refs[0].methods) == method);
			assert(refs[0].data_off == refs[1].data_off);
			corrupt = refs[0].data_off & HAMMER2_OFF_MASK;
		}
		assert(volume.Sync() == B_OK);

		// Prime the cache with the first logical block of each file.
		// Disconnect the device to expose any miss on the deduplicated alias.
		assert(volume.TrackMount() == B_OK);
		for (int i = 0; i < 2; i++) {
			Node* file;
			assert(volume.GetNode(HAMMER2_INODE_START + i, file) == B_OK);
			size_t bytes = kBlock;
			assert(volume.Read(*file, 0, sRead, bytes) == B_OK);
			volume.fd = -1;
			assert(volume.Read(*file, kBlock, sRead, bytes) == B_OK);
			assert(bytes == kBlock && memcmp(sData, sRead, bytes) == 0);
			Ref other = file->refs.items[1];
			other.modify_tid++;
			assert(volume.ReadBlock(other, sRead, sizeof(sRead)) == B_IO_ERROR);
			volume.fd = fd;
		}
	}
	{
		Volume volume(fd, size);
		assert(volume.Mount("DATA", true) == B_OK);
		assert(volume.Check(false) == B_OK);
		for (int i = 0; i < 2; i++) {
			Node* file;
			assert(volume.GetNode(HAMMER2_INODE_START + i, file) == B_OK);
			size_t bytes = sizeof(sRead);
			assert(volume.Read(*file, 0, sRead, bytes) == B_OK);
			assert(bytes == sizeof(sRead) && memcmp(sRead, sData, bytes) == 0);
		}
		char byte;
		assert(pread(fd, &byte, 1, corrupt) == 1);
		byte ^= 1;
		assert(pwrite(fd, &byte, 1, corrupt) == 1);
		assert(volume.Check(false) == B_BAD_DATA);
	}
	CheckRoots(fd, size);
	close(fd);
	puts("LZ4, zlib, dedup, remount, 5 GiB freemap and bit flip verified");
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * bfs_corrupt: damages an unmounted BFS image in one of the ways that
 * checkfs is supposed to find, so that checkfs can be tested against it.
 * This is triage tooling: it writes the image directly and knows only small
 * volumes (the nodes and runs it edits must sit in the first direct run).
 *
 * usage: bfs_corrupt <image> <damage> <arguments>
 *   rename <ino> <char>          change the first character of the inode's
 *                                name (the directory entry keeps the old
 *                                one): "names don't match"
 *   relink <dir-ino> <name> <ino>
 *                                point the directory entry <name> to another
 *                                inode, as a stale entry to a reused inode
 *                                would: the inode is reached twice, its name
 *                                matches one entry only
 *   share <ino-a> <ino-b>        give inode b the first data run of inode a:
 *                                "blocks already set"
 *   badrun <ino> [<index>]       point the data run <index> (default 0) of
 *                                the inode's direct runs past the end of
 *                                the volume
 *   btree <dir-ino>              break the root node of the directory's
 *                                B+tree (key count larger than the node)
 *   badinode <ino>               break the magic of the inode: it cannot be
 *                                opened, its entry and blocks are invalid
 *   bitmap-clear <ino>           mark the first data block of the inode free
 *                                in the block bitmap: "blocks weren't
 *                                allocated"
 *   bitmap-set <block>           mark an unused block as used: leaked block
 *   entry <ino> indirect <index> (bad|dup)
 *   entry <ino> double <index> <sub> (bad|dup)
 *                                damage the run <index> of the indirect
 *                                array, or the run <sub> of the array in
 *                                entry <index> of the double indirect array:
 *                                "bad" points it past the end of the volume,
 *                                "dup" makes it the run before it (shared
 *                                blocks)
 *   info <ino>                   print the inode's runs, change nothing
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>


// Offsets in the on-disk structures (bfs.h, BPlusTree.h); all little endian.
enum {
	SB_OFFSET = 512,
	SB_BLOCK_SIZE = 40,
	SB_NUM_BLOCKS = 48,
	SB_BLOCKS_PER_AG = 72,
	SB_AG_SHIFT = 76,
	SB_NUM_AGS = 80,

	INODE_MODE = 20,
	INODE_DATA = 72,
	INODE_SMALL_DATA = 232,

	TREE_ROOT = 16,
	TREE_NODE_SIZE = 4,
	NODE_KEY_COUNT = 24,
	NODE_KEY_LENGTH = 26,
	NODE_KEYS = 28,

	FILE_NAME_NAME = 0x13,
};

static int sFD;
static uint32_t sBlockSize;
static int32_t sAGShift;
static int64_t sNumBlocks;


static void
die(const char* message)
{
	fprintf(stderr, "bfs_corrupt: %s\n", message);
	exit(1);
}


static void
read_at(int64_t offset, void* buffer, size_t size)
{
	if (pread(sFD, buffer, size, offset) != (ssize_t)size)
		die("read failed");
}


static void
write_at(int64_t offset, const void* buffer, size_t size)
{
	if (pwrite(sFD, buffer, size, offset) != (ssize_t)size)
		die("write failed");
}


static uint16_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }
static uint32_t le32(const uint8_t* p)
	{ return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t le64(const uint8_t* p)
	{ return le32(p) | ((uint64_t)le32(p + 4) << 32); }
static void put16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t* p, uint32_t v)
	{ put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t* p, uint64_t v)
	{ put32(p, v); put32(p + 4, v >> 32); }


static int64_t
run_block(const uint8_t* run)
{
	return ((int64_t)le32(run) << sAGShift) | le16(run + 4);
}


static uint8_t*
load_inode(int64_t ino)
{
	uint8_t* inode = malloc(sBlockSize);
	read_at(ino * sBlockSize, inode, sBlockSize);
	if (le32(inode) != 0x3bbe0ad9)
		die("not an inode (bad magic)");
	return inode;
}


static void
store_inode(int64_t ino, uint8_t* inode)
{
	write_at(ino * sBlockSize, inode, sBlockSize);
}


/*!	Returns the byte offset of the first node of the directory's B+tree data
	stream (the header) and the node size. */
static int64_t
tree_start(int64_t dirIno, uint32_t* nodeSize)
{
	uint8_t* dir = load_inode(dirIno);
	int64_t start = run_block(dir + INODE_DATA) * sBlockSize;
	int64_t runBytes = (int64_t)le16(dir + INODE_DATA + 6) * sBlockSize;
	free(dir);
	uint8_t header[32];
	read_at(start, header, sizeof(header));
	if (le32(header) != 0x69f6c2e8)
		die("not a B+tree (bad header magic)");
	*nodeSize = le32(header + TREE_NODE_SIZE);
	int64_t root = le64(header + TREE_ROOT);
	if (root >= runBytes)
		die("root node not in the first run");
	return start;
}


static void
set_bitmap_bit(int64_t block, int used)
{
	// The bitmap starts in block 1, one bit per block, 32-bit words.
	int64_t offset = sBlockSize + block / 8;
	uint8_t byte;
	read_at(offset, &byte, 1);
	if (used)
		byte |= 1 << (block % 8);
	else
		byte &= ~(1 << (block % 8));
	write_at(offset, &byte, 1);
}


int
main(int argc, char** argv)
{
	if (argc < 4)
		die("usage: bfs_corrupt <image> <damage> <arguments> (see source)");
	const char* damage = argv[2];
	sFD = open(argv[1], strcmp(damage, "info") == 0 ? O_RDONLY : O_RDWR);
	if (sFD < 0)
		die("cannot open the image");

	uint8_t super[512];
	read_at(SB_OFFSET, super, sizeof(super));
	if (le32(super + 32) != 0x42465331)
		die("not a BFS image (bad super block magic)");
	sBlockSize = le32(super + SB_BLOCK_SIZE);
	sAGShift = (int32_t)le32(super + SB_AG_SHIFT);
	sNumBlocks = (int64_t)le64(super + SB_NUM_BLOCKS);

	if (strcmp(damage, "info") == 0) {
		int64_t ino = atoll(argv[3]);
		uint8_t* inode = load_inode(ino);
		printf("inode %lld mode %o first run block %lld length %u size %lld\n",
			(long long)ino, le32(inode + INODE_MODE),
			(long long)run_block(inode + INODE_DATA),
			le16(inode + INODE_DATA + 6),
			(long long)le64(inode + INODE_DATA + 136));
		printf("ranges: direct %lld indirect %lld double %lld\n",
			(long long)le64(inode + INODE_DATA + 96),
			(long long)le64(inode + INODE_DATA + 112),
			(long long)le64(inode + INODE_DATA + 128));
		return 0;
	}

	if (strcmp(damage, "entry") == 0 && argc >= 6) {
		int64_t ino = atoll(argv[3]);
		int isDouble = strcmp(argv[4], "double") == 0;
		int64_t index = atoll(argv[5]);
		int64_t sub = isDouble && argc >= 7 ? atoll(argv[6]) : 0;
		const char* action = argv[isDouble ? 7 : 6];
		if (isDouble && argc < 8)
			die("missing arguments");
		uint8_t* inode = load_inode(ino);
		int64_t runsPerBlock = sBlockSize / 8;
		uint8_t* array = inode + INODE_DATA + (isDouble ? 120 : 104);
		if (le16(array + 6) == 0)
			die("the inode has no such array");
		uint8_t block[65536];
		int64_t position;
		if (isDouble) {
			// the array in entry index of the double indirect array
			read_at((run_block(array) + index / runsPerBlock) * sBlockSize,
				block, sBlockSize);
			uint8_t* run = block + (index % runsPerBlock) * 8;
			if (le16(run + 6) == 0)
				die("no such double indirect entry");
			position = (run_block(run) + sub / runsPerBlock) * sBlockSize;
			index = sub;
		} else
			position = (run_block(array) + index / runsPerBlock) * sBlockSize;

		read_at(position, block, sBlockSize);
		uint8_t* run = block + (index % runsPerBlock) * 8;
		if (le16(run + 6) == 0)
			die("no such entry");
		if (strcmp(action, "bad") == 0) {
			int32_t numAGs = (int32_t)le32(super + SB_NUM_AGS);
			printf("entry %lld: allocation group %u -> %d\n",
				(long long)index, le32(run), numAGs + 5);
			put32(run, numAGs + 5);
		} else {
			if (index % runsPerBlock == 0)
				die("dup needs an entry before it in the same block");
			printf("entry %lld: block %lld -> %lld\n", (long long)index,
				(long long)run_block(run), (long long)run_block(run - 8));
			memcpy(run, run - 8, 8);
		}
		write_at(position, block, sBlockSize);
		return 0;
	}

	if (strcmp(damage, "rename") == 0 && argc == 5) {
		int64_t ino = atoll(argv[3]);
		uint8_t* inode = load_inode(ino);
		uint8_t* small = inode + INODE_SMALL_DATA;
		// the name is the first small_data item
		if (le16(small + 4) != 1 || small[8] != FILE_NAME_NAME)
			die("the first small_data item is not the name");
		// small_data: type, name_size, data_size, then the item's name
		// ("\x13"), three bytes of padding, then the data: the file name
		uint8_t* name = small + 8 + le16(small + 4) + 3;
		printf("renaming \"%.*s\": first character to '%c'\n",
			le16(small + 6), name, argv[4][0]);
		name[0] = argv[4][0];
		store_inode(ino, inode);
		return 0;
	}

	if (strcmp(damage, "relink") == 0 && argc == 6) {
		uint32_t nodeSize;
		int64_t start = tree_start(atoll(argv[3]), &nodeSize);
		uint8_t header[32];
		read_at(start, header, sizeof(header));
		int64_t nodeOffset = start + le64(header + TREE_ROOT);
		uint8_t* node = malloc(nodeSize);
		read_at(nodeOffset, node, nodeSize);
		if ((int64_t)le64(node + 16) != -1)
			die("root node is not a leaf (directory too large)");
		uint16_t count = le16(node + NODE_KEY_COUNT);
		uint16_t keyLength = le16(node + NODE_KEY_LENGTH);
		uint32_t lengths = (NODE_KEYS + keyLength + 7) & ~7u;
		uint32_t values = lengths + count * 2;
		const char* name = argv[4];
		uint16_t previous = 0;
		for (uint16_t i = 0; i < count; i++) {
			uint16_t end = le16(node + lengths + i * 2);
			if (end - previous == strlen(name)
				&& memcmp(node + NODE_KEYS + previous, name, strlen(name))
					== 0) {
				printf("entry \"%s\": inode %lld -> %s\n", name,
					(long long)le64(node + values + i * 8), argv[5]);
				put64(node + values + i * 8, atoll(argv[5]));
				write_at(nodeOffset, node, nodeSize);
				return 0;
			}
			previous = end;
		}
		die("entry not found in the root node");
	}

	if (strcmp(damage, "share") == 0 && argc == 5) {
		uint8_t* a = load_inode(atoll(argv[3]));
		uint8_t* b = load_inode(atoll(argv[4]));
		printf("inode %s first run: block %lld -> %lld\n", argv[4],
			(long long)run_block(b + INODE_DATA),
			(long long)run_block(a + INODE_DATA));
		memcpy(b + INODE_DATA, a + INODE_DATA, 8);
		store_inode(atoll(argv[4]), b);
		return 0;
	}

	if (strcmp(damage, "badrun") == 0) {
		int64_t ino = atoll(argv[3]);
		int index = argc > 4 ? atoi(argv[4]) : 0;
		uint8_t* inode = load_inode(ino);
		uint8_t* run = inode + INODE_DATA + 8 * index;
		if (index < 0 || index >= 12 || le16(run + 6) == 0)
			die("the inode has no such direct run");
		int32_t numAGs = (int32_t)le32(super + SB_NUM_AGS);
		printf("inode %lld run %d: allocation group %u -> %d\n",
			(long long)ino, index, le32(run), numAGs + 5);
		put32(run, numAGs + 5);
		store_inode(ino, inode);
		return 0;
	}

	if (strcmp(damage, "btree") == 0) {
		uint32_t nodeSize;
		int64_t start = tree_start(atoll(argv[3]), &nodeSize);
		uint8_t header[32];
		read_at(start, header, sizeof(header));
		int64_t nodeOffset = start + le64(header + TREE_ROOT);
		uint8_t node[32];
		read_at(nodeOffset, node, sizeof(node));
		printf("root node key count %u -> %u\n", le16(node + NODE_KEY_COUNT),
			nodeSize);
		put16(node + NODE_KEY_COUNT, nodeSize);
		write_at(nodeOffset, node, sizeof(node));
		return 0;
	}

	if (strcmp(damage, "badinode") == 0 && argc == 4) {
		int64_t ino = atoll(argv[3]);
		uint8_t* inode = load_inode(ino);
		printf("breaking the magic of inode %lld\n", (long long)ino);
		inode[0] ^= 0xff;
		store_inode(ino, inode);
		return 0;
	}

	if (strcmp(damage, "bitmap-clear") == 0) {
		uint8_t* inode = load_inode(atoll(argv[3]));
		int64_t block = run_block(inode + INODE_DATA);
		printf("marking block %lld free\n", (long long)block);
		set_bitmap_bit(block, 0);
		return 0;
	}

	if (strcmp(damage, "bitmap-set") == 0) {
		int64_t block = atoll(argv[3]);
		if (block <= 0 || block >= sNumBlocks)
			die("block out of range");
		printf("marking block %lld used\n", (long long)block);
		set_bitmap_bit(block, 1);
		return 0;
	}

	die("unknown damage or wrong arguments");
	return 1;
}

// SPDX-License-Identifier: MIT
// Host test. Run in an empty scratch directory, with the device path as argv[1].
#include "Volume.h"

#include <assert.h>
#include <stdio.h>

using namespace Hammer2;


static char sData[2 * kBlock];
static char sRead[sizeof(sData)];


int
main(int argc, char** argv)
{
	assert(argc == 2);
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
	close(fd);
	puts("LZ4, zlib, dedup, remount, 5 GiB freemap and bit flip verified");
}

// SPDX-License-Identifier: MIT
// Run in an empty directory on a disposable 160 MiB volume. Keep an offline
// snapshot of a known file alongside the test and check it after unmount.
#include <assert.h>
#include <fcntl.h>
#include <fs_attr.h>
#include <fs_query.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <TypeConstants.h>
#include <unistd.h>


static uint32_t sBlock[16384];
static uint32_t sOriginal[16384];


static void
Fill()
{
	static uint32_t state = 159;
	for (size_t i = 0; i < 16384; i++) {
		state ^= state << 13;
		state ^= state >> 17;
		state ^= state << 5;
		sBlock[i] = state;
	}
}


int
main()
{
	struct stat st;
	assert(stat(".", &st) == 0);
	for (int i = 0; i < 500; i++) {
		char path[32];
		snprintf(path, sizeof(path), "hold-%04d", i);
		int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
		assert(fd >= 0 && close(fd) == 0);
	}
	Fill();
	memcpy(sOriginal, sBlock, sizeof(sOriginal));
	int pin = open("pin", O_CREAT | O_EXCL | O_RDWR, 0600);
	assert(pin >= 0);
	assert(write(pin, sBlock, sizeof(sBlock)) == sizeof(sBlock));
	assert(fs_write_attr(pin, "test", B_RAW_TYPE, 0, sBlock, sizeof(sBlock))
		== sizeof(sBlock));
	int attr = fs_fopen_attr(pin, "test", B_RAW_TYPE, O_RDONLY);
	assert(attr >= 0 && fsync(pin) == 0);
	DIR* cursor = fs_open_query(st.st_dev, "name=hold-*", 0);
	assert(cursor != NULL && fs_read_query(cursor) != NULL);
	assert(unlink("pin") == 0);
	for (int pass = 0; pass < 40; pass++) {
		int fd = open("rotate", O_CREAT | O_EXCL | O_RDWR, 0600);
		assert(fd >= 0);
		for (int i = 0; i < 128; i++) {
			Fill();
			assert(write(fd, sBlock, sizeof(sBlock)) == sizeof(sBlock));
		}
		assert(fsync(fd) == 0 && close(fd) == 0);
		assert(unlink("rotate") == 0);
		sync();
	}
	assert(pread(pin, sBlock, sizeof(sBlock), 0) == sizeof(sBlock));
	assert(memcmp(sOriginal, sBlock, sizeof(sBlock)) == 0);
	assert(read(attr, sBlock, sizeof(sBlock)) == sizeof(sBlock));
	assert(memcmp(sOriginal, sBlock, sizeof(sBlock)) == 0);
	assert(fs_close_attr(attr) == 0 && close(pin) == 0);
	unsigned count = 1;
	while (fs_read_query(cursor))
		count++;
	assert(count == 500 && fs_close_query(cursor) == 0);
	puts("320 MiB rotated, open unlinked data, attribute and 500 cursor entries verified");
	return 0;
}

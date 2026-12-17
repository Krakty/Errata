// SPDX-License-Identifier: MIT
// Run "write" and "read" in the same scratch directory across a remount.
#include <assert.h>
#include <fcntl.h>
#include <fs_attr.h>
#include <stdio.h>
#include <string.h>
#include <TypeConstants.h>
#include <unistd.h>


static uint8 sPattern[150001];
static uint8 sCopy[sizeof(sPattern)];


int
main(int argc, char** argv)
{
	assert(argc == 2);
	bool create = strcmp(argv[1], "write") == 0;
	assert(create || strcmp(argv[1], "read") == 0);
	for (size_t i = 0; i < sizeof(sPattern); i++)
		sPattern[i] = (i * 71 + i / 973) % 251;
	const char mime[] = "text/plain";
	int fd = open(create ? "original" : "linked",
		create ? O_CREAT | O_RDWR | O_EXCL : O_RDWR, 0644);
	assert(fd >= 0);
	if (create) {
		assert(fs_write_attr(fd, "BEOS:TYPE", B_MIME_STRING_TYPE, 0,
			mime, sizeof(mime)) == sizeof(mime));
		assert(fs_write_attr(fd, "data", B_RAW_TYPE, 0, sPattern,
			sizeof(sPattern)) == sizeof(sPattern));
		int attr = fs_fopen_attr(fd, "_trk/qrylastchange", B_INT32_TYPE, O_CREAT | O_RDWR);
		int32 number = 159;
		assert(attr >= 0 && write(attr, &number, sizeof(number)) == sizeof(number));
		assert(fs_close_attr(attr) == 0);
		assert(link("original", "linked") == 0);
		assert(unlink("original") == 0);
		assert(fsync(fd) == 0);
	}
	attr_info info;
	assert(fs_stat_attr(fd, "BEOS:TYPE", &info) == 0);
	assert(info.type == B_MIME_STRING_TYPE && info.size == sizeof(mime));
	assert(fs_read_attr(fd, "BEOS:TYPE", info.type, 0, sCopy, sizeof(sCopy))
		== sizeof(mime) && memcmp(mime, sCopy, sizeof(mime)) == 0);
	assert(fs_stat_attr(fd, "data", &info) == 0 && info.type == B_RAW_TYPE);
	assert(fs_read_attr(fd, "data", B_RAW_TYPE, 0, sCopy, sizeof(sCopy))
		== sizeof(sCopy) && memcmp(sPattern, sCopy, sizeof(sCopy)) == 0);
	int32 number = 0;
	assert(fs_read_attr(fd, "_trk/qrylastchange", B_INT32_TYPE, 0, &number, sizeof(number))
		== sizeof(number) && number == 159);
	DIR* dir = fs_fopen_attr_dir(fd);
	assert(dir);
	for (int i = 0; i < 2; i++) {
		int count = 0;
		while (fs_read_attr_dir(dir))
			count++;
		assert(count == 3);
		fs_rewind_attr_dir(dir);
	}
	assert(fs_close_attr_dir(dir) == 0);
	if (!create) {
		assert(fs_remove_attr(fd, "_trk/qrylastchange") == 0);
		assert(fs_stat_attr(fd, "_trk/qrylastchange", &info) != 0);
	}
	close(fd);
	printf("%s verified MIME, int32, 150001 bytes, hard link and attribute iteration\n",
		argv[1]);
	return 0;
}

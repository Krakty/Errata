// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <sys/stat.h>

#include "Volume.h"

using namespace Hammer2;


static status_t
Run(Volume& volume, const char* command, const char* argument, const char* label)
{
	if (strcmp(command, "newfs") == 0)
		return volume.Format(argument ? argument : "DATA");

	bool check = strcmp(command, "check") == 0;
	bool snapshot = strcmp(command, "snapshot") == 0;
	bool rollback = strcmp(command, "rollback") == 0;
	bool cleanup = strcmp(command, "cleanup") == 0;
	status_t result = volume.Mount(label, !snapshot && !rollback && !cleanup);
	if (result != B_OK)
		return result;
	if (snapshot || rollback)
		return volume.Snapshot(argument, rollback);
	if (check || cleanup) {
		result = volume.Check(cleanup);
		if (result == B_OK)
			printf("Verified reachable HAMMER2 blocks and checksums.\n");
		return result;
	}
	if (!strcmp(command, "info")) {
		printf("HAMMER2 version %u, %llu bytes, %llu free, transaction %llu\n",
			volume.header.version, (unsigned long long)volume.size,
			(unsigned long long)volume.header.allocator_free,
			(unsigned long long)volume.header.modify_tid);
	}
	for (size_t i = 0; i < volume.super.refs.count; i++) {
		Node node;
		result = volume.Load(volume.super.refs.items[i], node);
		if (result != B_OK)
			return result;
		printf("%s\t%.*s\n", node.inode.meta.pfs_subtype ? "SNAPSHOT" : "PFS",
			node.inode.meta.name_len, (const char*)node.inode.filename);
	}
	return B_OK;
}


int
main(int argc, char** argv)
{
	const char* app = strrchr(argv[0], '/');
	app = app ? app + 1 : argv[0];
	const char* command = NULL;
	if (!strcmp(app, "newfs_hammer2"))
		command = "newfs";
	else if (!strcmp(app, "fsck_hammer2"))
		command = "check";
	else if (argc >= 2) {
		command = argv[1];
		argc--;
		argv++;
	}
	bool format = command && !strcmp(command, "newfs");
	bool change = command && (!strcmp(command, "snapshot") || !strcmp(command, "rollback"));
	bool clean = command && !strcmp(command, "cleanup");
	if (!command || argc < 2 || (change && (argc < 3 || argc > 4))
		|| (format && argc > 3) || (!change && !format && argc != 2)
		|| (!format && !change && !clean && strcmp(command, "info")
			&& strcmp(command, "pfs") && strcmp(command, "check"))) {
		fprintf(stderr, "Usage (unmounted devices only)\n"
			"  newfs_hammer2 device [label]\n  fsck_hammer2 device\n"
			"  hammer2 info|pfs|cleanup device\n"
			"  hammer2 snapshot|rollback device name [pfs]\n");
		return 2;
	}
	int fd = open(argv[1], format || change || clean ? O_RDWR | O_EXCL : O_RDONLY);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	off_t size = lseek(fd, 0, SEEK_END);
#ifdef __HAIKU__
	if (size <= 0 && ioctl(fd, B_GET_DEVICE_SIZE, &size, sizeof(size)) < 0)
		size = 0;
#endif
	Volume* volume = new(std::nothrow) Volume(fd, size > 0 ? size : 0);
	status_t result = volume ? Run(*volume, command, argc > 2 ? argv[2] : NULL,
		argc > 3 ? argv[3] : NULL) : B_NO_MEMORY;
	delete volume;
	close(fd);
	if (result != B_OK)
		fprintf(stderr, "%s failed on %s (status %d)\n", command, argv[1], (int)result);
	return result == B_OK ? 0 : 1;
}

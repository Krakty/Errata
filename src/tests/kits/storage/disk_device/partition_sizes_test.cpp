/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * partition_sizes_test: makes the changes that DriveSetup makes, through the
 * same disk device API, and checks the partition sizes that end up in the
 * partition table on disk (ticket #10208). Run it on a scratch disk only:
 * it erases the disk.
 *
 * usage: partition_sizes_test <raw device> bfs
 *            format the whole disk with BFS, without a partition table
 *        partition_sizes_test <raw device> mbr
 *            initialize the disk with an Intel partition map and add
 *            partitions of 20 GiB, 30 GiB and the rest, as in the ticket
 *        partition_sizes_test <raw device> check
 *            read the partition map from disk, and compare it with what
 *            "mbr" asked for, with the size of the disk and with what the
 *            disk device API reports
 */

#include <DiskDevice.h>
#include <DiskDeviceRoster.h>
#include <DiskSystem.h>
#include <Partition.h>
#include <PartitioningInfo.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const off_t kGiB = 1024LL * 1024 * 1024;
static const off_t kSizes[] = { 20 * kGiB, 30 * kGiB, 0 };
	// 0: the rest of the disk


static void
fail(const char* what, status_t status)
{
	printf("FAIL: %s: %s\n", what, strerror(status));
	exit(1);
}


static void
print_partitions(BDiskDevice& device)
{
	printf("device: size %lld, block size %u, content \"%s\"\n",
		(long long)device.Size(), (unsigned)device.BlockSize(),
		device.ContentType() != NULL ? device.ContentType() : "");
	for (int32 i = 0; i < device.CountChildren(); i++) {
		BPartition* child = device.ChildAt(i);
		printf("  child %d: offset %lld size %lld (%.2f GiB) block size %u "
			"type \"%s\"\n", (int)i, (long long)child->Offset(),
			(long long)child->Size(), (double)child->Size() / kGiB,
			(unsigned)child->BlockSize(),
			child->Type() != NULL ? child->Type() : "");
	}
}


int
main(int argc, char** argv)
{
	if (argc != 3) {
		printf("usage: %s <raw device> bfs|mbr|check\n", argv[0]);
		return 2;
	}
	const char* path = argv[1];
	const char* step = argv[2];

	BDiskDeviceRoster roster;
	BDiskDevice device;
	status_t status = roster.GetDeviceForPath(path, &device);
	if (status != B_OK)
		fail("GetDeviceForPath", status);
	print_partitions(device);

	if (strcmp(step, "check") == 0) {
		int fd = open(path, O_RDONLY);
		uint8 mbr[512];
		if (fd < 0 || pread(fd, mbr, sizeof(mbr), 0) != sizeof(mbr))
			fail("read MBR", B_IO_ERROR);
		close(fd);
		if (mbr[510] != 0x55 || mbr[511] != 0xaa) {
			printf("FAIL: no MBR signature\n");
			return 1;
		}
		bool ok = true;
		off_t end = 0;
		for (int i = 0; i < 3; i++) {
			const uint8* entry = mbr + 446 + i * 16;
			uint32 start = entry[8] | (entry[9] << 8) | (entry[10] << 16)
				| ((uint32)entry[11] << 24);
			uint32 count = entry[12] | (entry[13] << 8) | (entry[14] << 16)
				| ((uint32)entry[15] << 24);
			off_t size = (off_t)count * 512;
			printf("  MBR entry %d: start sector %u, %u sectors (%.2f GiB)\n",
				i, start, count, (double)size / kGiB);
			if (kSizes[i] != 0) {
				// DriveSetup rounds to the partition alignment, so allow
				// a few MiB
				off_t difference = size - kSizes[i];
				if (difference < -8 * 1024 * 1024
					|| difference > 8 * 1024 * 1024) {
					printf("    wrong size: asked for %.2f GiB\n",
						(double)kSizes[i] / kGiB);
					ok = false;
				}
			} else if ((off_t)start * 512 + size
					< device.Size() - 16 * 1024 * 1024) {
				printf("    does not reach the end of the disk\n");
				ok = false;
			}
			if ((off_t)start * 512 + size > device.Size()) {
				printf("    ends %lld bytes past the end of the disk\n",
					(long long)((off_t)start * 512 + size - device.Size()));
				ok = false;
			}
			if ((off_t)start * 512 < end) {
				printf("    overlaps the previous entry\n");
				ok = false;
			}
			end = (off_t)start * 512 + size;
			if (i < device.CountChildren()
				&& device.ChildAt(i)->Size() != size) {
				printf("    the API reports %lld bytes\n",
					(long long)device.ChildAt(i)->Size());
				ok = false;
			}
		}
		printf(ok ? "PASS: partition sizes on disk are as asked\n"
			: "FAIL: partition sizes on disk differ from what was asked\n");
		return ok ? 0 : 1;
	}

	status = device.PrepareModifications();
	if (status != B_OK)
		fail("PrepareModifications", status);

	if (strcmp(step, "bfs") == 0) {
		BString name("Whole");
		status = device.ValidateInitialize("Be File System", &name, "");
		if (status == B_OK)
			status = device.Initialize("Be File System", name.String(), "");
		if (status != B_OK)
			fail("Initialize BFS", status);
	} else if (strcmp(step, "mbr") == 0) {
		status = device.ValidateInitialize("Intel Partition Map", NULL, "");
		if (status == B_OK)
			status = device.Initialize("Intel Partition Map", NULL, "");
		if (status != B_OK)
			fail("Initialize Intel Partition Map", status);
		for (int i = 0; i < 3; i++) {
			BPartitioningInfo info;
			status = device.GetPartitioningInfo(&info);
			if (status != B_OK)
				fail("GetPartitioningInfo", status);
			off_t offset;
			off_t size;
			// DriveSetup creates in the first free space
			if (info.GetPartitionableSpaceAt(0, &offset, &size) != B_OK)
				fail("no free space", B_ERROR);
			if (kSizes[i] != 0 && kSizes[i] < size)
				size = kSizes[i];
			// as DriveSetup's CreateParametersPanel passes them
			status = device.ValidateCreateChild(&offset, &size,
				"Be File System", NULL, "active false");
			if (status != B_OK)
				fail("ValidateCreateChild", status);
			status = device.CreateChild(offset, size, "Be File System", NULL,
				"active false");
			if (status != B_OK)
				fail("CreateChild", status);
			printf("  created child at %lld, %lld bytes (%.2f GiB)\n",
				(long long)offset, (long long)size, (double)size / kGiB);
		}
	} else {
		printf("unknown step %s\n", step);
		return 2;
	}

	status = device.CommitModifications();
	if (status != B_OK)
		fail("CommitModifications", status);
	printf("committed\n");
	return 0;
}

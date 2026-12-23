/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Renaming a FAT volume has to change every copy of the label on disk: the
	label field of the boot sector, the volume label entry of the root
	directory and, on FAT32, the label field of the backup boot sector. A
	rename that reports success must leave them equal, also on a volume where
	they differed before (RenkuOS/Source #977).

	Usage: fat_volume_rename_test <device or image>...

	Every argument is an unmounted FAT12, FAT16 or FAT32 volume that has a
	label in its boot sector and a volume label entry in its root directory,
	as "mkfs -t fat" and "mkfs.fat -n" make them. THE VOLUME IS WRITTEN TO: its
	label is changed and its boot sector and root directory are patched.
	The test mounts the volume, renames it, unmounts it and reads the copies
	of the label from the device. It prints one line per check and exits with
	1 if a check failed. It leaves the label "ELEVENCHARS" in all copies.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fs_info.h>
#include <fs_interface.h>
#include <fs_volume.h>
#include <OS.h>

#include <syscalls.h>


static const size_t kLabelLength = 11;
static const uint8 kExtendedBootSignature = 0x29;
static const uint8 kAttributeVolume = 0x08;
static const uint8 kAttributeLongName = 0x0f;
static const uint8 kSlotEmpty = 0x00;
static const uint8 kSlotDeleted = 0xe5;

static int sFailures = 0;


struct Volume {
	const char*	device;
	int			fatBits;
	off_t		bootLabelOffset;
	off_t		backupLabelOffset;
	off_t		rootDirOffset;
	size_t		rootDirSize;
};


static uint16
read16(const uint8* buffer, size_t offset)
{
	return buffer[offset] | (buffer[offset + 1] << 8);
}


static uint32
read32(const uint8* buffer, size_t offset)
{
	return read16(buffer, offset) | ((uint32)read16(buffer, offset + 2) << 16);
}


static void
check(bool passed, const Volume& volume, const char* step, const char* what)
{
	printf("%s: FAT%d %s: %s: %s\n", passed ? "ok" : "FAILED", volume.fatBits, volume.device,
		step, what);
	if (!passed)
		sFailures++;
}


static bool
read_at(const Volume& volume, off_t offset, void* buffer, size_t size)
{
	int fd = open(volume.device, O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t bytesRead = read_pos(fd, offset, buffer, size);
	close(fd);
	return bytesRead == (ssize_t)size;
}


/*!	The devices are written in whole sectors, as a raw device does not take
	anything else.
*/
static bool
write_at(const Volume& volume, off_t offset, const void* buffer, size_t size)
{
	uint8 sector[4096];
	const off_t sectorSize = 512;
	off_t start = offset / sectorSize * sectorSize;
	size_t length = (offset - start + size + sectorSize - 1) / sectorSize * sectorSize;
	if (length > sizeof(sector))
		return false;

	int fd = open(volume.device, O_RDWR);
	if (fd < 0)
		return false;
	bool done = read_pos(fd, start, sector, length) == (ssize_t)length;
	if (done) {
		memcpy(sector + (offset - start), buffer, size);
		done = write_pos(fd, start, sector, length) == (ssize_t)length;
	}
	if (done)
		done = fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP;
	close(fd);
	return done;
}


static bool
parse_boot_sector(Volume& volume)
{
	uint8 boot[512];
	if (!read_at(volume, 0, boot, sizeof(boot)) || boot[510] != 0x55 || boot[511] != 0xaa)
		return false;

	uint32 bytesPerSector = read16(boot, 11);
	uint32 sectorsPerCluster = boot[13];
	uint32 reservedSectors = read16(boot, 14);
	uint32 fatCount = boot[16];
	uint32 rootEntries = read16(boot, 17);
	uint32 totalSectors = read16(boot, 19);
	if (totalSectors == 0)
		totalSectors = read32(boot, 32);
	uint32 fatSectors = read16(boot, 22);
	if (bytesPerSector < 512 || sectorsPerCluster == 0 || fatCount == 0)
		return false;

	if (fatSectors == 0) {
		// FAT32: the root directory is a cluster chain, of which the first
		// cluster is searched, as the file system does
		fatSectors = read32(boot, 36);
		uint32 rootCluster = read32(boot, 44);
		off_t dataStart = (off_t)(reservedSectors + fatCount * fatSectors) * bytesPerSector;
		uint32 backupSector = read16(boot, 50);
		volume.fatBits = 32;
		volume.bootLabelOffset = 0x47;
		if (backupSector > 0 && backupSector < reservedSectors)
			volume.backupLabelOffset = (off_t)backupSector * bytesPerSector + 0x47;
		volume.rootDirSize = sectorsPerCluster * bytesPerSector;
		volume.rootDirOffset = dataStart + (off_t)(rootCluster - 2) * volume.rootDirSize;
	} else {
		uint32 rootSectors = (rootEntries * 32 + bytesPerSector - 1) / bytesPerSector;
		uint32 dataSectors = totalSectors - reservedSectors - fatCount * fatSectors - rootSectors;
		volume.fatBits = dataSectors / sectorsPerCluster < 4085 ? 12 : 16;
		volume.bootLabelOffset = 0x2b;
		volume.rootDirSize = rootEntries * 32;
		volume.rootDirOffset = (off_t)(reservedSectors + fatCount * fatSectors) * bytesPerSector;
	}

	return boot[volume.bootLabelOffset - 5] == kExtendedBootSignature;
}


/*!	Returns the device offset of the volume label entry of the root
	directory, or -1 if there is none.
*/
static off_t
find_root_label(const Volume& volume)
{
	uint8* rootDir = (uint8*)malloc(volume.rootDirSize);
	if (rootDir == NULL || !read_at(volume, volume.rootDirOffset, rootDir, volume.rootDirSize)) {
		free(rootDir);
		return -1;
	}

	off_t found = -1;
	for (size_t offset = 0; offset < volume.rootDirSize; offset += 32) {
		const uint8* entry = rootDir + offset;
		if (entry[0] == kSlotEmpty)
			break;
		if (entry[0] != kSlotDeleted && entry[11] != kAttributeLongName
			&& (entry[11] & kAttributeVolume) != 0) {
			found = volume.rootDirOffset + offset;
			break;
		}
	}

	free(rootDir);
	return found;
}


/*!	Mounts the volume, renames it and unmounts it again.
	\param nameBefore Set to the name the mounted volume had, if not NULL.
	\return What the rename returned, or B_NOT_SUPPORTED if the volume could
		not be mounted or unmounted.
*/
static status_t
rename_volume(const Volume& volume, const char* name, char* nameBefore)
{
	char mountPoint[B_PATH_NAME_LENGTH];
	snprintf(mountPoint, sizeof(mountPoint), "/tmp/fat_volume_rename_test.%d", (int)getpid());
	mkdir(mountPoint, 0755);

	dev_t device = fs_mount_volume(mountPoint, volume.device, "fat", 0, NULL);
	if (device < 0) {
		printf("mounting %s failed: %s\n", volume.device, strerror(device));
		rmdir(mountPoint);
		return B_NOT_SUPPORTED;
	}

	fs_info info;
	memset(&info, 0, sizeof(info));
	fs_stat_dev(device, &info);
	if (nameBefore != NULL)
		strlcpy(nameBefore, info.volume_name, B_FILE_NAME_LENGTH);

	strlcpy(info.volume_name, name, sizeof(info.volume_name));
	status_t status = _kern_write_fs_info(device, &info, FS_WRITE_FSINFO_NAME);

	// Tracker looks at a volume that appears, which keeps it busy for a moment
	status_t unmounted = B_BUSY;
	for (int tries = 0; unmounted == B_BUSY && tries < 100; tries++) {
		if (tries > 0)
			snooze(100000);
		unmounted = fs_unmount_volume(mountPoint, 0);
	}
	rmdir(mountPoint);
	if (unmounted != B_OK) {
		printf("unmounting %s failed: %s\n", volume.device, strerror(unmounted));
		return B_NOT_SUPPORTED;
	}

	return status;
}


/*!	Checks that all copies of the label on disk are \a expected, which is
	space padded to 11 characters. \a rootLabelOffset is -1 for a volume that
	has no label in its root directory.
*/
static void
check_labels(const Volume& volume, const char* step, off_t rootLabelOffset, const char* expected)
{
	char label[kLabelLength + 1];
	char message[128];

	memset(label, 0, sizeof(label));
	bool isRead = read_at(volume, volume.bootLabelOffset, label, kLabelLength);
	snprintf(message, sizeof(message), "boot sector label is \"%s\", expected \"%s\"", label,
		expected);
	check(isRead && memcmp(label, expected, kLabelLength) == 0, volume, step, message);

	if (volume.backupLabelOffset >= 0) {
		memset(label, 0, sizeof(label));
		isRead = read_at(volume, volume.backupLabelOffset, label, kLabelLength);
		snprintf(message, sizeof(message), "backup boot sector label is \"%s\", expected \"%s\"",
			label, expected);
		check(isRead && memcmp(label, expected, kLabelLength) == 0, volume, step, message);
	}

	if (rootLabelOffset < 0)
		return;

	memset(label, 0, sizeof(label));
	isRead = read_at(volume, rootLabelOffset, label, kLabelLength);
	snprintf(message, sizeof(message), "root directory label is \"%s\", expected \"%s\"", label,
		expected);
	check(isRead && memcmp(label, expected, kLabelLength) == 0, volume, step, message);
}


static void
test_volume(const char* device)
{
	Volume volume;
	volume.device = device;
	volume.fatBits = 0;
	volume.backupLabelOffset = -1;
	if (!parse_boot_sector(volume)) {
		check(false, volume, "setup", "a FAT boot sector with an extended boot signature");
		return;
	}
	off_t rootLabelOffset = find_root_label(volume);
	if (rootLabelOffset < 0) {
		check(false, volume, "setup", "a volume label entry in the root directory");
		return;
	}

	char nameBefore[B_FILE_NAME_LENGTH];
	const char* step = "both copies agree";
	status_t status = rename_volume(volume, "RENAMED1", NULL);
	check(status == B_OK, volume, step, "rename returns B_OK");
	check_labels(volume, step, rootLabelOffset, "RENAMED1   ");
	check(find_root_label(volume) == rootLabelOffset, volume, step, "label entry stays in place");

	// A volume that another system or an interrupted rename left with two
	// different labels. The mounted name is the root directory's.
	step = "boot sector label differs";
	check(write_at(volume, volume.bootLabelOffset, "STOCKREN   ", kLabelLength), volume, step,
		"patch the boot sector label");
	status = rename_volume(volume, "NEWHALF", nameBefore);
	check(strcmp(nameBefore, "RENAMED1") == 0, volume, step,
		"mounted with the root directory label");
	check(status == B_OK, volume, step, "rename returns B_OK");
	check_labels(volume, step, rootLabelOffset, "NEWHALF    ");

	// A volume that has its label in the boot sector only.
	step = "no label in the root directory";
	uint8 deleted = kSlotDeleted;
	check(write_at(volume, rootLabelOffset, &deleted, 1), volume, step,
		"delete the volume label entry");
	status = rename_volume(volume, "BOOTONLY", nameBefore);
	check(strcmp(nameBefore, "NEWHALF") == 0, volume, step, "mounted with the boot sector label");
	check(status == B_OK, volume, step, "rename returns B_OK");
	check_labels(volume, step, -1, "BOOTONLY   ");
	check(find_root_label(volume) < 0, volume, step, "no label entry appears");
	// put the entry back for the steps that follow
	check(write_at(volume, rootLabelOffset, "BOOTONLY   ", kLabelLength), volume, step,
		"restore the volume label entry");

	step = "lower case and a space";
	status = rename_volume(volume, "my disk", nameBefore);
	check(strcmp(nameBefore, "BOOTONLY") == 0, volume, step, "mounted with the restored label");
	check(status == B_OK, volume, step, "rename returns B_OK");
	check_labels(volume, step, rootLabelOffset, "MY DISK    ");

	step = "longest label";
	status = rename_volume(volume, "ELEVENCHARS", nameBefore);
	check(strcmp(nameBefore, "MY DISK") == 0, volume, step, "mounted as \"MY DISK\"");
	check(status == B_OK, volume, step, "rename returns B_OK");
	check_labels(volume, step, rootLabelOffset, "ELEVENCHARS");

	// The file system has no way to remove a label: an empty name is
	// refused, and no copy may change.
	step = "empty name";
	status = rename_volume(volume, "", NULL);
	check(status == B_BAD_VALUE, volume, step, "rename returns B_BAD_VALUE");
	check_labels(volume, step, rootLabelOffset, "ELEVENCHARS");
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <device or image>...\n"
			"Every volume named is written to.\n", argv[0]);
		return 2;
	}

	for (int i = 1; i < argc; i++)
		test_volume(argv[i]);

	printf("%s: %d failed\n", sFailures == 0 ? "PASSED" : "FAILED", sFailures);
	return sFailures == 0 ? 0 : 1;
}

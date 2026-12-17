/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * bfs_rewrite_soak: hunts the silent file corruption of tickets #10765,
 * #12676 and #16605 (text and settings files holding garbage, or another
 * file's contents, after hours of use). Writers rewrite their files the way
 * applications do, while other processes churn the block allocator and push
 * the system into swap. Every round ends with a check of all files from the
 * cache, an unmount, a mount and a check from disk.
 *
 * File contents are a function of (file, generation), so the expected
 * contents need no copy: "expect" mode prints the CRC of a generation, and
 * the CRC list that each round prints can be checked anywhere, including on
 * the host, with the same program.
 *
 * Writes use four styles, chosen per write:
 *   0 replace by rename: write "<name>.tmp", fsync, rename over the file
 *     (BFile-based settings writers, StyledEdit's safe save)
 *   1 in place: open with O_TRUNC, write (BMessage::Flatten to a BFile)
 *   2 in place without truncation: write the new contents over the old,
 *     then ftruncate to the new size
 *   3 partial: rewrite one region of the current contents, then append
 * and set two attributes, one small (small_data) and one of up to 8 KiB
 * (attribute directory), both a function of the generation too.
 *
 * usage: bfs_rewrite_soak run <device> <mount point> <rounds> <seconds>
 *            <writers> <files per writer> <hog MB>
 *        bfs_rewrite_soak expect <file> <generation>
 * The volume on <device> must be mounted on <mount point>, and nothing else
 * may use it. Exit status 0: no corruption found.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __HAIKU__
#	include <fs_attr.h>
#	include <TypeConstants.h>
#endif


#define MAX_SIZE (256 * 1024)
#define BLOB_MAX 8192

static const char* sMount;
static int sStyleMask = 0xf;
	// SOAK_STYLES: bit mask of the write styles to use
static int sAttributes = 1;
	// SOAK_ATTRIBUTES=0: don't write attributes
static int sChurners = 2;
	// SOAK_CHURNERS: number of churn processes
static int sSync = 0;
	// SOAK_FSYNC=1: fsync after every rewrite
static int sFiles;
static uint32_t* sGeneration;
	// shared: committed generation of each file, 0: not written yet
static uint8_t* sLastStyle;
	// shared: the style of the last write of each file


static uint32_t
mix(uint32_t x)
{
	x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b;
	x ^= x >> 16;
	return x;
}


static uint32_t
crc32(const uint8_t* data, size_t size)
{
	uint32_t crc = 0xffffffff;
	for (size_t i = 0; i < size; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
	}
	return ~crc;
}


/*!	Text lines that name the file, the generation and the line, so that a
	misplaced block tells where it came from. */
static size_t
generate(int file, uint32_t generation, uint8_t* buffer)
{
	uint32_t r = mix(file * 0x9e3779b9 + generation);
	size_t size = 64 + r % (r & 0x100 ? MAX_SIZE - 64 : 4096);
	size_t done = 0;
	for (uint32_t line = 0; done < size; line++) {
		char text[96];
		int length = snprintf(text, sizeof(text),
			"file %04d gen %08u line %06u %08x the quick brown fox\n", file,
			generation, line, mix(r + line));
		if (done + length > size)
			length = size - done;
		memcpy(buffer + done, text, length);
		done += length;
	}
	return size;
}


static size_t
generate_blob(int file, uint32_t generation, uint8_t* buffer)
{
	uint32_t r = mix(file * 0x85ebca6b + generation * 7 + 1);
	size_t size = 1 + r % BLOB_MAX;
	for (size_t i = 0; i < size; i++)
		buffer[i] = (uint8_t)mix(r + i);
	return size;
}


static void
file_path(int file, char* path, size_t size, const char* suffix)
{
	snprintf(path, size, "%s/soak/f%04d%s", sMount, file, suffix);
}


static int
write_all(int fd, const uint8_t* data, size_t size)
{
	while (size > 0) {
		ssize_t written = write(fd, data, size);
		if (written <= 0)
			return -1;
		data += written;
		size -= written;
	}
	return 0;
}


static int
set_attributes(int fd, int file, uint32_t generation, uint8_t* blob)
{
	if (!sAttributes)
		return 0;
#ifdef __HAIKU__
	if (fs_write_attr(fd, "renku:gen", B_UINT32_TYPE, 0, &generation,
			sizeof(generation)) != sizeof(generation))
		return -1;
	size_t size = generate_blob(file, generation, blob);
	if (fs_write_attr(fd, "renku:blob", B_RAW_TYPE, 0, blob, size)
			!= (ssize_t)size)
		return -1;
#endif
	(void)fd; (void)file; (void)generation; (void)blob;
	return 0;
}


static int
rewrite(int file, uint32_t generation, int style, uint8_t* data,
	uint8_t* blob)
{
	char path[512];
	file_path(file, path, sizeof(path), "");
	size_t size = generate(file, generation, data);
	int fd;
	if (style == 0 || sGeneration[file] == 0) {
		char temp[512];
		file_path(file, temp, sizeof(temp), ".tmp");
		fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0 || write_all(fd, data, size) != 0
			|| set_attributes(fd, file, generation, blob) != 0
			|| fsync(fd) != 0) {
			perror("rewrite (rename)");
			return -1;
		}
		close(fd);
		if (rename(temp, path) != 0) {
			perror("rename");
			return -1;
		}
		return 0;
	}
	if (style == 1) {
		fd = open(path, O_WRONLY | O_TRUNC);
		if (fd < 0 || write_all(fd, data, size) != 0) {
			perror("rewrite (truncate)");
			return -1;
		}
	} else if (style == 2) {
		fd = open(path, O_WRONLY);
		if (fd < 0 || write_all(fd, data, size) != 0
			|| ftruncate(fd, size) != 0) {
			perror("rewrite (overwrite)");
			return -1;
		}
	} else {
		// partial: the new generation's contents, written as a region in
		// the middle first, then the rest
		fd = open(path, O_WRONLY);
		size_t start = size / 3;
		size_t length = size / 3;
		if (fd < 0 || pwrite(fd, data + start, length, start)
				!= (ssize_t)length
			|| pwrite(fd, data, start, 0) != (ssize_t)start
			|| pwrite(fd, data + start + length, size - start - length,
				start + length) != (ssize_t)(size - start - length)
			|| ftruncate(fd, size) != 0) {
			perror("rewrite (partial)");
			return -1;
		}
	}
	if (set_attributes(fd, file, generation, blob) != 0) {
		perror("attributes");
		return -1;
	}
	if (sSync)
		fsync(fd);
	close(fd);
	return 0;
}


static void
writer(int index, int filesPerWriter, time_t end)
{
	uint8_t* data = malloc(MAX_SIZE);
	uint8_t* blob = malloc(BLOB_MAX);
	uint32_t r = mix(getpid() + index);
	while (time(NULL) < end) {
		int file = index * filesPerWriter + (r = mix(r)) % filesPerWriter;
		uint32_t generation = sGeneration[file] + 1;
		int style;
		do {
			style = (r = mix(r)) % 4;
		} while ((sStyleMask & (1 << style)) == 0);
		if (rewrite(file, generation, style, data, blob) != 0)
			_exit(3);
		sGeneration[file] = generation;
		sLastStyle[file] = style;
	}
	_exit(0);
}


/*!	Creates, copies, moves and deletes unrelated files, as downloads and
	builds do, so that freed blocks and inodes get reused all the time. */
static void
churner(int index, time_t end)
{
	uint8_t* data = calloc(1, 1024 * 1024);
	uint32_t r = mix(getpid() * 31 + index);
	int count = 0;
	while (time(NULL) < end) {
		char path[512], target[512];
		snprintf(path, sizeof(path), "%s/churn/c%d-%d", sMount, index,
			count % 64);
		int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			write_all(fd, data, (r = mix(r)) % (1024 * 1024));
			close(fd);
		}
		snprintf(target, sizeof(target), "%s/churn/m%d-%d", sMount, index,
			count % 16);
		rename(path, target);
		if ((r & 3) == 0) {
			snprintf(path, sizeof(path), "%s/churn/c%d-%d", sMount, index,
				(count + 32) % 64);
			unlink(path);
		}
		count++;
	}
	_exit(0);
}


static void
hog(size_t megabytes, time_t end)
{
	while (time(NULL) < end) {
		size_t size = megabytes << 20;
		uint8_t* area = mmap(NULL, size, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (area == MAP_FAILED)
			_exit(0);
		for (size_t offset = 0; offset < size && time(NULL) < end;
				offset += 4096)
			area[offset] = 1;
		munmap(area, size);
	}
	_exit(0);
}


/*!	Checks every file against its committed generation. Prints one line per
	bad file. Returns the number of bad files. */
static int
verify(const char* when, FILE* crcList)
{
	uint8_t* expected = malloc(MAX_SIZE);
	uint8_t* actual = malloc(MAX_SIZE + 1);
	uint8_t* blob = malloc(BLOB_MAX);
	uint8_t* actualBlob = malloc(BLOB_MAX + 1);
	int bad = 0;
	for (int file = 0; file < sFiles; file++) {
		uint32_t generation = sGeneration[file];
		if (generation == 0)
			continue;
		char path[512];
		file_path(file, path, sizeof(path), "");
		size_t size = generate(file, generation, expected);
		int fd = open(path, O_RDONLY);
		ssize_t bytes = fd < 0 ? -1 : read(fd, actual, MAX_SIZE + 1);
		const char* problem = NULL;
		if (fd < 0)
			problem = "cannot open";
		else if (bytes != (ssize_t)size)
			problem = "wrong size";
		else if (memcmp(expected, actual, size) != 0)
			problem = "wrong contents";
#ifdef __HAIKU__
		uint32_t attrGeneration = 0;
		if (sAttributes) {
			if (problem == NULL && (fs_read_attr(fd, "renku:gen", B_UINT32_TYPE,
					0, &attrGeneration, sizeof(attrGeneration))
						!= sizeof(attrGeneration)
					|| attrGeneration != generation))
				problem = "wrong generation attribute";
			size_t blobSize = generate_blob(file, generation, blob);
			if (problem == NULL && (fs_read_attr(fd, "renku:blob", B_RAW_TYPE, 0,
					actualBlob, BLOB_MAX + 1) != (ssize_t)blobSize
					|| memcmp(blob, actualBlob, blobSize) != 0))
				problem = "wrong blob attribute";
		}
#endif
		if (problem != NULL) {
			bad++;
			printf("CORRUPT (%s): file %d gen %u: %s (%zd of %zu bytes)\n",
				when, file, generation, problem, bytes, size);
			if (bytes > 0) {
				// show where it differs and what is there instead
				ssize_t at = 0;
				while (at < bytes && at < (ssize_t)size
					&& expected[at] == actual[at])
					at++;
				printf("  first difference at %zd: \"%.60s\"\n", at,
					at < bytes ? (char*)actual + at : "");
				// whose data is it, and how old?
				ssize_t line = at - at % 64;
				int owner;
				unsigned ownerGeneration;
				if (line + 64 <= bytes && sscanf((char*)actual + line,
						"file %d gen %u", &owner, &ownerGeneration) == 2
					&& owner >= 0 && owner < sFiles) {
					printf("  it holds file %d gen %u at offset %zd; file %d "
						"is at gen %u now; last write style here %d, "
						"there %d\n", owner, ownerGeneration, line, owner,
						sGeneration[owner], sLastStyle[file],
						sLastStyle[owner]);
				}
			}
		}
		if (crcList != NULL) {
			fprintf(crcList, "%d %u %08x\n", file, generation,
				bytes > 0 ? crc32(actual, bytes) : 0);
		}
		if (fd >= 0)
			close(fd);
	}
	free(expected);
	free(actual);
	free(blob);
	free(actualBlob);
	return bad;
}


static int
run(int argc, char** argv)
{
	const char* device = argv[2];
	sMount = argv[3];
	int rounds = atoi(argv[4]);
	int seconds = atoi(argv[5]);
	int writers = atoi(argv[6]);
	int filesPerWriter = atoi(argv[7]);
	size_t hogMB = atoi(argv[8]);
	sFiles = writers * filesPerWriter;
	if (getenv("SOAK_STYLES") != NULL)
		sStyleMask = strtol(getenv("SOAK_STYLES"), NULL, 0) & 0xf;
	if (sStyleMask == 0)
		sStyleMask = 0xf;
	if (getenv("SOAK_ATTRIBUTES") != NULL)
		sAttributes = atoi(getenv("SOAK_ATTRIBUTES"));
	if (getenv("SOAK_CHURNERS") != NULL)
		sChurners = atoi(getenv("SOAK_CHURNERS"));
	if (getenv("SOAK_FSYNC") != NULL)
		sSync = atoi(getenv("SOAK_FSYNC"));
	printf("styles 0x%x, attributes %d, churners %d\n", sStyleMask,
		sAttributes, sChurners);
	sGeneration = mmap(NULL, sFiles * sizeof(uint32_t),
		PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset(sGeneration, 0, sFiles * sizeof(uint32_t));
	sLastStyle = mmap(NULL, sFiles, PROT_READ | PROT_WRITE,
		MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	char path[512];
	snprintf(path, sizeof(path), "%s/soak", sMount);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/churn", sMount);
	mkdir(path, 0755);

	int corrupt = 0;
	for (int round = 1; round <= rounds; round++) {
		time_t end = time(NULL) + seconds;
		int children = 0;
		for (int i = 0; i < writers; i++, children++) {
			if (fork() == 0)
				writer(i, filesPerWriter, end);
		}
		for (int i = 0; i < sChurners; i++, children++) {
			if (fork() == 0)
				churner(i, end);
		}
		if (hogMB > 0) {
			if (fork() == 0)
				hog(hogMB, end);
			children++;
		}
		int failed = 0;
		for (; children > 0; children--) {
			int status;
			if (wait(&status) > 0 && (!WIFEXITED(status)
					|| WEXITSTATUS(status) != 0))
				failed++;
		}
		uint64_t writes = 0;
		for (int file = 0; file < sFiles; file++)
			writes += sGeneration[file];

		int bad = verify("cache", NULL);
		sync();
		char command[1024];
		snprintf(command, sizeof(command), "unmount %s && mount -t bfs %s %s",
			sMount, device, sMount);
		if (system(command) != 0) {
			printf("FAIL: round %d: remount failed\n", round);
			return 1;
		}
		snprintf(path, sizeof(path), "crc-round%d.txt", round);
		FILE* crcList = fopen(path, "w");
		bad += verify("disk", crcList);
		fclose(crcList);
		corrupt += bad;
		printf("round %d: %llu generations written, %d writer failures, "
			"%d corrupt files\n", round, (unsigned long long)writes, failed,
			bad);
		fflush(stdout);
		if (failed > 0)
			return 1;
	}
	printf(corrupt == 0 ? "PASS: no corruption in %d rounds\n"
		: "FAIL: corruption found\n", rounds);
	return corrupt == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 4 && strcmp(argv[1], "expect") == 0) {
		uint8_t* data = malloc(MAX_SIZE);
		size_t size = generate(atoi(argv[2]), strtoul(argv[3], NULL, 10),
			data);
		printf("%08x\n", crc32(data, size));
		return 0;
	}
	if (argc == 9 && strcmp(argv[1], "run") == 0)
		return run(argc, argv);
	fprintf(stderr, "usage: see the comment at the top of the source\n");
	return 2;
}

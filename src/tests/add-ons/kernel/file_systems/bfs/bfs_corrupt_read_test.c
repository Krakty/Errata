/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * bfs_corrupt_read_test: reads a file whose second block run points past
 * the end of the volume. That used to enter the kernel debugger ("BFS
 * panics!") on KDEBUG builds: damaged media took the machine down. Now the
 * read has to fail, the volume has to turn read-only, and after mounting it
 * again checkfs has to repair it.
 *
 * usage: bfs_corrupt_read_test [<bfs_corrupt>]
 *   <bfs_corrupt> defaults to "bfs_corrupt" in the directory of this test.
 *   Needs to run as root (diskimage, mkfs, mount). Exit status 0: PASS.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static int
run(const char* format, ...) __attribute__((format(printf, 1, 2)));

static int
run(const char* format, ...)
{
	char command[4096];
	va_list args;
	va_start(args, format);
	vsnprintf(command, sizeof(command), format, args);
	va_end(args);
	return system(command);
}


static void
output(char* line, size_t size, const char* command)
{
	line[0] = '\0';
	FILE* pipe = popen(command, "r");
	if (pipe == NULL)
		return;
	if (fgets(line, size, pipe) != NULL)
		line[strcspn(line, "\n")] = '\0';
	pclose(pipe);
}


/*!	Reads the whole file; returns the number of bytes read, and the error
	that ended the read in \a _error (0 at its end). */
static ssize_t
read_all(const char* path, int* _error)
{
	*_error = 0;
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		*_error = errno;
		return -1;
	}
	char buffer[4096];
	ssize_t total = 0;
	while (1) {
		ssize_t bytes = read(fd, buffer, sizeof(buffer));
		if (bytes < 0) {
			*_error = errno;
			break;
		}
		if (bytes == 0)
			break;
		total += bytes;
	}
	close(fd);
	return total;
}


int
main(int argc, char** argv)
{
	char self[1024];
	strlcpy(self, argv[0], sizeof(self));
	char* slash = strrchr(self, '/');
	if (slash != NULL)
		*slash = '\0';
	else
		strcpy(self, ".");
	char corrupt[1100];
	snprintf(corrupt, sizeof(corrupt), "%s/bfs_corrupt", self);
	const char* corruptTool = argc > 1 ? argv[1] : corrupt;

	char dir[1024];
	if (getcwd(dir, sizeof(dir)) == NULL)
		return 1;
	char image[1100], mountPoint[1100], file[1200], command[1300];
	char device[256];
	snprintf(image, sizeof(image), "%s/corrupt-read.img", dir);
	snprintf(mountPoint, sizeof(mountPoint), "%s/corrupt-read.mnt", dir);
	snprintf(file, sizeof(file), "%s/file_a", mountPoint);

	run("diskimage unregister %s >/dev/null 2>&1", image);
	unlink(image);
	if (run("dd if=/dev/zero of=%s bs=1M count=32 2>/dev/null", image) != 0)
		return 1;
	snprintf(command, sizeof(command),
		"diskimage register %s | grep -o '/dev/[^ ]*raw'", image);
	output(device, sizeof(device), command);
	mkdir(mountPoint, 0755);
	if (device[0] == '\0'
		|| run("mkfs -q -t bfs %s CorruptRead >/dev/null 2>&1", device) != 0
		|| run("mount -t bfs %s %s", device, mountPoint) != 0
		|| run("yes a | head -c 3000 > %s; yes b | head -c 3000 > %s/file_b;"
			" yes a | head -c 3000 >> %s; sync", file, mountPoint, file) != 0) {
		printf("FAIL: setting up the image\n");
		return 2;
	}
	struct stat st;
	stat(file, &st);
	ino_t inode = st.st_ino;
	run("unmount %s", mountPoint);
	if (run("%s %s badrun %lld 1", corruptTool, image, (long long)inode) != 0
		|| run("mount -t bfs %s %s", device, mountPoint) != 0) {
		printf("FAIL: damaging the image\n");
		return 2;
	}

	int failed = 0;
	int error;
	ssize_t bytes = read_all(file, &error);
	printf("reading the damaged file: %zd bytes, then \"%s\"\n", bytes,
		strerror(error));
	if (error == 0) {
		printf("FAIL: the read did not fail\n");
		failed = 1;
	}

	char newFile[1200];
	snprintf(newFile, sizeof(newFile), "%s/new", mountPoint);
	int fd = open(newFile, O_CREAT | O_WRONLY, 0644);
	printf("creating a file afterwards: %s\n",
		fd < 0 ? strerror(errno) : "succeeded");
	if (fd >= 0) {
		printf("FAIL: the volume did not turn read-only\n");
		close(fd);
		failed = 1;
	}

	// mount it again (writable), and repair it
	run("unmount %s", mountPoint);
	if (run("mount -t bfs %s %s", device, mountPoint) != 0) {
		printf("FAIL: mounting again\n");
		return 1;
	}
	run("checkfs %s >/dev/null 2>&1", mountPoint);
	char line[64];
	snprintf(command, sizeof(command),
		"checkfs -c %s 2>&1 | grep -c 'inode = '", mountPoint);
	output(line, sizeof(line), command);
	printf("checkfs -c after the repair: %d problems\n", atoi(line));
	bytes = read_all(file, &error);
	printf("reading the repaired file: %zd bytes, then \"%s\"\n", bytes,
		strerror(error));
	if (atoi(line) != 0 || error != 0 || bytes < 3000) {
		printf("FAIL: checkfs did not repair the volume\n");
		failed = 1;
	}

	run("unmount %s; diskimage unregister %s >/dev/null", mountPoint, device);
	unlink(image);
	rmdir(mountPoint);

	printf(failed == 0 ? "PASS\n" : "FAIL\n");
	return failed;
}

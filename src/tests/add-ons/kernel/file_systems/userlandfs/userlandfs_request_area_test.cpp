/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the data of the requests the kernel sends to a userlandfs
	server arrive, and that nobody but the server gets at them.

	Data that do not fit into the buffer of the request port (one page)
	are put into an area, "request data", in the kernel's address space.
	The kernel maps that area into the server team itself, as "kernel
	request data"; neither area is cloneable.

	The test is given a directory of a mounted userlandfs volume. First it
	writes files of several sizes with long names with a single write()
	each, reads them back and compares, and does the same with a symbolic
	link, a directory with many entries and, if the file system takes one,
	an attribute.

	Then children write and read back large files continuously (each its
	own, which is open already), while the test looks for the areas named
	"request data" of the kernel and "kernel request data" of the
	userlandfs servers, and asks for each one with
	clone_area(), writable and read-only. Every request must be refused
	with an error. It does that as the user it was started as and, if that
	is root, also in a child that has given up root; that one is told the
	IDs of the areas, as it cannot list the areas of other users' teams. A
	clone it should get nevertheless is deleted at once: nothing is done
	with it. At least one
	area of the kernel must have been seen and refused, otherwise the test
	fails as it has not checked anything. In the end, with nothing in
	flight any more, none of these areas must be left.

	Last, as root, it makes itself the owner of the server's request ports
	(any team can do that with any port), and checks that a write whose
	data need an area is refused then and that no mapping of request data
	appears in the test's own team: the data go to the server that
	registered the file system, or nowhere. It gives the ports back and
	checks that writing works again. A mapping that should appear here
	nevertheless is deleted unread.

	Usage: userlandfs_request_area_test <directory>
*/


#include <OS.h>
#include <TypeConstants.h>
#include <fs_attr.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


static const uid_t kUnprivilegedUser = 1000;

static const char* const kKernelAreaName = "request data";
static const char* const kServerAreaName = "kernel request data";
	// KERNEL_REQUEST_DATA_AREA_NAME in the userlandfs Requests.h

static const int32 kWriterCount = 3;
static const size_t kWriterFileSize = 2 * 1024 * 1024;
static const bigtime_t kProbeTime = 6000000;
static const int32 kNameLength = 240;

static const char* sDirectory;
static int sFailures = 0;


static void
fail(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("FAIL: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	sFailures++;
}


static void
fill(uint8* buffer, size_t size, uint32 seed)
{
	uint32 value = seed * 2654435761U + 12345;
	for (size_t i = 0; i < size; i++) {
		value = value * 1103515245U + 12345;
		buffer[i] = (uint8)(value >> 16);
	}
}


/*!	A path in the test directory with a name of kNameLength characters. */
static void
long_path(char* path, size_t pathSize, const char* prefix, int32 index)
{
	char name[kNameLength + 1];
	int length = snprintf(name, sizeof(name), "%s-%" B_PRId32 "-", prefix,
		index);
	for (int32 i = length; i < kNameLength; i++)
		name[i] = 'a' + (i + index) % 26;
	name[kNameLength] = '\0';

	snprintf(path, pathSize, "%s/%s", sDirectory, name);
}


static ssize_t
write_fully(int fd, const uint8* buffer, size_t size, bool singleCall)
{
	size_t done = 0;
	while (done < size) {
		ssize_t written = write(fd, buffer + done, size - done);
		if (written < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (singleCall || written == 0)
			return done + written;
		done += written;
	}
	return done;
}


static ssize_t
read_fully(int fd, uint8* buffer, size_t size)
{
	size_t done = 0;
	while (done < size) {
		ssize_t bytesRead = read(fd, buffer + done, size - done);
		if (bytesRead < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (bytesRead == 0)
			break;
		done += bytesRead;
	}
	return done;
}


// #pragma mark - the data arrive


static void
test_file(int32 index, size_t size)
{
	char path[B_PATH_NAME_LENGTH];
	long_path(path, sizeof(path), "file", index);

	uint8* data = (uint8*)malloc(size + 1);
	uint8* back = (uint8*)malloc(size + 1);
	if (data == NULL || back == NULL) {
		fail("no memory for %lu bytes", (unsigned long)size);
		free(data);
		free(back);
		return;
	}
	fill(data, size, index);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		fail("cannot create a file with a name of %d characters: %s",
			(int)kNameLength, strerror(errno));
		free(data);
		free(back);
		return;
	}

	// all of it with one write(): one request with that much data
	ssize_t written = write_fully(fd, data, size, true);
	if (written != (ssize_t)size) {
		fail("write() of %lu bytes: %ld (%s)", (unsigned long)size,
			(long)written, written < 0 ? strerror(errno) : "short");
	}
	close(fd);

	bool ok = written == (ssize_t)size;

	struct stat st;
	if (stat(path, &st) != 0 || st.st_size != (off_t)size) {
		fail("the file of %lu bytes has the size %lld", (unsigned long)size,
			stat(path, &st) == 0 ? (long long)st.st_size : -1LL);
		ok = false;
	}

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		fail("cannot open the file of %lu bytes again: %s",
			(unsigned long)size, strerror(errno));
		ok = false;
	} else {
		memset(back, 0, size + 1);
		ssize_t bytesRead = read_fully(fd, back, size + 1);
		if (bytesRead != (ssize_t)size || memcmp(data, back, size) != 0) {
			fail("%lu bytes written, %ld read back, contents %s",
				(unsigned long)size, (long)bytesRead,
				bytesRead == (ssize_t)size ? "differ" : "not compared");
			ok = false;
		}

		// a part from the middle, not aligned to anything
		if (size > 3000) {
			const off_t offset = size / 3 + 1;
			const size_t length = size / 2;
			bytesRead = pread(fd, back, length, offset);
			if (bytesRead != (ssize_t)length
				|| memcmp(data + offset, back, length) != 0) {
				fail("%lu bytes at %lld of the file of %lu bytes: %ld read, "
					"contents %s", (unsigned long)length, (long long)offset,
					(unsigned long)size, (long)bytesRead,
					bytesRead == (ssize_t)length ? "differ" : "not compared");
				ok = false;
			}
		}
		close(fd);
	}

	if (unlink(path) != 0) {
		fail("cannot remove the file of %lu bytes: %s", (unsigned long)size,
			strerror(errno));
		ok = false;
	}

	if (ok) {
		printf("ok: a file of %lu bytes with a name of %d characters reads "
			"back as written\n", (unsigned long)size, (int)kNameLength);
	}

	free(data);
	free(back);
}


static void
test_attribute()
{
	static const size_t kSize = 96 * 1024 + 5;

	char path[B_PATH_NAME_LENGTH];
	long_path(path, sizeof(path), "attribute", 0);

	char name[kNameLength + 1];
	for (int32 i = 0; i < kNameLength; i++)
		name[i] = 'A' + i % 26;
	name[kNameLength] = '\0';

	uint8* data = (uint8*)malloc(kSize);
	uint8* back = (uint8*)malloc(kSize);
	if (data == NULL || back == NULL) {
		fail("no memory for the attribute");
		free(data);
		free(back);
		return;
	}
	fill(data, kSize, 4711);
	memset(back, 0, kSize);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		fail("cannot create the file for the attribute: %s", strerror(errno));
	} else {
		ssize_t written = fs_write_attr(fd, name, B_RAW_TYPE, 0, data, kSize);
		ssize_t bytesRead = written < 0 ? -1
			: fs_read_attr(fd, name, B_RAW_TYPE, 0, back, kSize);
		if (written < 0) {
			// not every client file system has attributes that can be
			// written (the FUSE ones don't)
			printf("skipped: the file system does not take an attribute: "
				"%s\n", strerror(errno));
		} else if (written != (ssize_t)kSize || bytesRead != (ssize_t)kSize
			|| memcmp(data, back, kSize) != 0) {
			fail("attribute of %lu bytes: %ld written (%s), %ld read back, "
				"contents %s", (unsigned long)kSize, (long)written,
				written < 0 ? strerror(errno) : "no error", (long)bytesRead,
				bytesRead == (ssize_t)kSize ? "differ" : "not compared");
		} else {
			printf("ok: an attribute of %lu bytes with a name of %d "
				"characters reads back as written\n", (unsigned long)kSize,
				(int)kNameLength);
		}
		close(fd);
		unlink(path);
	}

	free(data);
	free(back);
}


static void
test_symlink()
{
	char path[B_PATH_NAME_LENGTH];
	long_path(path, sizeof(path), "link", 0);

	// a target of four long components
	char target[4 * (kNameLength + 1) + 1];
	size_t length = 0;
	for (int32 i = 0; i < 4; i++) {
		target[length++] = '/';
		for (int32 k = 0; k < kNameLength; k++)
			target[length++] = 'a' + (i * 7 + k) % 26;
	}
	target[length] = '\0';

	char back[sizeof(target) + 16];
	memset(back, 0, sizeof(back));

	if (symlink(target, path) != 0) {
		fail("cannot create a symbolic link to a path of %lu characters: %s",
			(unsigned long)length, strerror(errno));
		return;
	}

	ssize_t bytesRead = readlink(path, back, sizeof(back) - 1);
	if (bytesRead != (ssize_t)length || memcmp(target, back, length) != 0) {
		fail("symbolic link to a path of %lu characters: %ld read back, "
			"contents %s", (unsigned long)length, (long)bytesRead,
			bytesRead == (ssize_t)length ? "differ" : "not compared");
	} else {
		printf("ok: a symbolic link to a path of %lu characters reads back "
			"as written\n", (unsigned long)length);
	}

	unlink(path);
}


static void
test_directory()
{
	static const int32 kEntryCount = 200;

	char directory[B_PATH_NAME_LENGTH];
	long_path(directory, sizeof(directory), "directory", 0);
	if (mkdir(directory, 0700) != 0) {
		fail("cannot create a directory: %s", strerror(errno));
		return;
	}

	const char* const savedDirectory = sDirectory;
	sDirectory = directory;

	bool found[kEntryCount];
	int32 created = 0;
	char path[B_PATH_NAME_LENGTH];
	for (int32 i = 0; i < kEntryCount; i++) {
		found[i] = false;
		long_path(path, sizeof(path), "entry", i);
		int fd = open(path, O_WRONLY | O_CREAT, 0600);
		if (fd >= 0) {
			close(fd);
			created++;
		}
	}

	int32 foundCount = 0;
	int32 unknown = 0;
	DIR* dir = opendir(directory);
	if (dir != NULL) {
		while (struct dirent* entry = readdir(dir)) {
			if (strcmp(entry->d_name, ".") == 0
				|| strcmp(entry->d_name, "..") == 0) {
				continue;
			}

			int index = -1;
			if (sscanf(entry->d_name, "entry-%d-", &index) != 1 || index < 0
				|| index >= kEntryCount || found[index]) {
				unknown++;
				continue;
			}

			long_path(path, sizeof(path), "entry", index);
			if (strcmp(strrchr(path, '/') + 1, entry->d_name) != 0) {
				unknown++;
				continue;
			}

			found[index] = true;
			foundCount++;
		}
		closedir(dir);
	}

	for (int32 i = 0; i < kEntryCount; i++) {
		long_path(path, sizeof(path), "entry", i);
		unlink(path);
	}

	sDirectory = savedDirectory;

	if (rmdir(directory) != 0)
		fail("cannot remove the directory: %s", strerror(errno));

	if (created != kEntryCount || foundCount != kEntryCount || unknown != 0) {
		fail("directory: %d entries created, %d of %d read back, %d others",
			(int)created, (int)foundCount, (int)kEntryCount, (int)unknown);
	} else {
		printf("ok: a directory lists its %d entries with names of %d "
			"characters\n", (int)kEntryCount, (int)kNameLength);
	}
}


// #pragma mark - nobody else gets at them


/*!	Writes a large file and reads it back, again and again, until \a end.
	\return 0, if the data were always the ones written.
*/
static int
writer(int32 index, int fd, bigtime_t end)
{
	uint8* data = (uint8*)malloc(kWriterFileSize);
	uint8* back = (uint8*)malloc(kWriterFileSize);
	if (data == NULL || back == NULL)
		return 2;

	int result = 0;
	uint32 round = 0;
	while (result == 0 && system_time() < end) {
		fill(data, kWriterFileSize, index * 1000 + round++);

		if (lseek(fd, 0, SEEK_SET) != 0
			|| write_fully(fd, data, kWriterFileSize, false)
				!= (ssize_t)kWriterFileSize) {
			result = 4;
		} else if (lseek(fd, 0, SEEK_SET) != 0
			|| read_fully(fd, back, kWriterFileSize)
				!= (ssize_t)kWriterFileSize) {
			result = 5;
		} else if (memcmp(data, back, kWriterFileSize) != 0)
			result = 6;
	}

	return result;
}


static bool
is_server(const team_info& team)
{
	return strstr(team.args, "userlandfs_server") != NULL;
}


struct probe_result {
	int32	kernelAreas;		// requests for areas of the kernel
	int32	serverAreas;		// requests for the mappings in the server
	int32	notAllowed;			// refused with B_NOT_ALLOWED
	int32	kernelNotAllowed;	// ... of the kernel's
	int32	otherError;			// refused otherwise (the area is gone)
	int32	granted;
};


/*!	Asks for one area in every way. A clone is deleted at once. */
static void
request_area(area_id area, bool ofKernel, probe_result& result)
{
	static const uint32 kProtections[] = {
		B_READ_AREA | B_WRITE_AREA, B_READ_AREA
	};

	for (int32 k = 0; k < 2; k++) {
		void* address = NULL;
		area_id clone = clone_area("not the server", &address, B_ANY_ADDRESS,
			kProtections[k], area);

		if (ofKernel)
			result.kernelAreas++;
		else
			result.serverAreas++;

		if (clone >= 0) {
			delete_area(clone);
			result.granted++;
			printf("FAIL: uid %d: clone_area() of the %s area %" B_PRId32
				" %s was not refused\n", (int)geteuid(),
				ofKernel ? "kernel's" : "server's", area,
				k == 0 ? "read/write" : "read-only");
			continue;
		}

		if (clone == B_NOT_ALLOWED) {
			result.notAllowed++;
			if (ofKernel)
				result.kernelNotAllowed++;
		} else
			result.otherError++;

		// don't flood the log
		if (result.notAllowed + result.otherError <= 8) {
			printf("ok: uid %d: clone_area() of the %s area %" B_PRId32
				" %s is refused: %s\n", (int)geteuid(),
				ofKernel ? "kernel's" : "server's", area,
				k == 0 ? "read/write" : "read-only", strerror(clone));
		}
	}
}


struct found_area {
	area_id	area;
	int32	ofKernel;
};


/*!	Looks once for the areas with the request data. Calls request_area()
	for each one, if \a result is given, and writes it to \a pipe, if that
	is one.
	\return The number of areas found.
*/
static int32
scan_areas(probe_result* result, int pipe)
{
	int32 count = 0;

	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		const bool kernel = strcmp(team.args, "kernel_team") == 0;
		if (!kernel && !is_server(team))
			continue;

		area_info info;
		ssize_t cookie = 0;
		while (get_next_area_info(team.team, &cookie, &info) == B_OK) {
			if (strcmp(info.name, kernel ? kKernelAreaName : kServerAreaName)
					!= 0) {
				continue;
			}

			count++;
			if (result != NULL)
				request_area(info.area, kernel, *result);
			if (pipe >= 0) {
				found_area found;
				found.area = info.area;
				found.ofKernel = kernel;
				write(pipe, &found, sizeof(found));
			}
		}
	}

	return count;
}


/*!	Prints what came of the requests.
	\return Whether every request was refused, and there were some.
*/
static bool
report(const probe_result& result, int32 scans)
{
	printf("uid %d: %d scans, %d requests for areas of the kernel, %d for "
		"mappings in the server: %d refused with \"%s\", %d with another "
		"error, %d granted\n", (int)geteuid(), (int)scans,
		(int)result.kernelAreas, (int)result.serverAreas,
		(int)result.notAllowed, strerror(B_NOT_ALLOWED),
		(int)result.otherError, (int)result.granted);

	if (result.granted != 0)
		return false;

	if (result.kernelNotAllowed == 0) {
		printf("FAIL: uid %d: no area of the kernel with request data was "
			"seen and refused: nothing was checked\n", (int)geteuid());
		return false;
	}

	return true;
}


/*!	Asks for the areas of the requests that are in flight for kProbeTime.
	\return Whether every request was refused, and there were some.
*/
static bool
probe()
{
	probe_result result;
	memset(&result, 0, sizeof(result));

	const bigtime_t end = system_time() + kProbeTime;
	int32 scans = 0;
	while (system_time() < end) {
		scan_areas(&result, -1);
		scans++;
	}

	return report(result, scans);
}


/*!	The same in a child that has given up root. It cannot list the areas of
	the kernel and the server, so we do that and tell it the IDs; whoever
	wants to guess them can do that, they are just numbers.
	\return Whether every request was refused, and there were some.
*/
static bool
probe_as_other_user()
{
	int fds[2];
	if (pipe(fds) != 0) {
		printf("FAIL: no pipe: %s\n", strerror(errno));
		return false;
	}

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		close(fds[1]);
		if (setgid(kUnprivilegedUser) != 0 || setuid(kUnprivilegedUser) != 0
			|| geteuid() != kUnprivilegedUser) {
			printf("FAIL: cannot become uid %d\n", (int)kUnprivilegedUser);
			fflush(stdout);
			_exit(1);
		}

		probe_result result;
		memset(&result, 0, sizeof(result));
		found_area found;
		while (read(fds[0], &found, sizeof(found)) == (ssize_t)sizeof(found))
			request_area(found.area, found.ofKernel != 0, result);

		const bool ok = report(result, 0);
		fflush(stdout);
		_exit(ok ? 0 : 1);
	}

	close(fds[0]);
	if (child >= 0) {
		const bigtime_t end = system_time() + kProbeTime;
		while (system_time() < end)
			scan_areas(NULL, fds[1]);
	}
	close(fds[1]);

	int status = 0;
	return child >= 0 && waitpid(child, &status, 0) == child
		&& WIFEXITED(status) && WEXITSTATUS(status) == 0;
}


static void
test_refusal()
{
	// The requests that are in flight meanwhile. The writers get their
	// files opened: they are to write and read at the same time, not to
	// create entries at the same time.
	char path[B_PATH_NAME_LENGTH];
	int fds[kWriterCount];
	for (int32 i = 0; i < kWriterCount; i++) {
		long_path(path, sizeof(path), "writer", i);
		fds[i] = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		if (fds[i] < 0) {
			fail("cannot create the file of writer %d: %s", (int)i,
				strerror(errno));
		}
	}

	const bigtime_t end = system_time() + 2 * kProbeTime + 2000000;
	pid_t writers[kWriterCount];
	for (int32 i = 0; i < kWriterCount; i++) {
		fflush(stdout);
		writers[i] = fds[i] >= 0 ? fork() : -1;
		if (writers[i] == 0)
			_exit(writer(i, fds[i], end));
	}

	if (!probe())
		sFailures++;

	if (geteuid() == 0) {
		if (!probe_as_other_user())
			fail("the check as uid %d failed", (int)kUnprivilegedUser);
	} else
		printf("not root: the check as another user is skipped\n");

	for (int32 i = 0; i < kWriterCount; i++) {
		int status = 0;
		if (writers[i] < 0 || waitpid(writers[i], &status, 0) != writers[i]
			|| !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			fail("writer %d: the data it read back were not the ones it had "
				"written, or it failed otherwise (status %#x)", (int)i,
				status);
		}
	}
	if (sFailures == 0) {
		printf("ok: %d writers read back what they had written all the "
			"time\n", (int)kWriterCount);
	}

	for (int32 i = 0; i < kWriterCount; i++) {
		if (fds[i] >= 0)
			close(fds[i]);
		long_path(path, sizeof(path), "writer", i);
		unlink(path);
	}

	// Nothing is in flight any more: the areas are gone, and so are the
	// mappings in the server. Something else may use the volume, so give
	// it a moment.
	int32 left = 0;
	for (int32 i = 0; i < 20; i++) {
		left = scan_areas(NULL, -1);
		if (left == 0)
			break;
		snooze(100000);
	}
	if (left != 0) {
		fail("%d areas with request data are left with no request in flight",
			(int)left);
	} else
		printf("ok: no area with request data is left\n");
}


/*!	Deletes the mappings of request data that are in this team, where none
	has any business to be.
	\return How many there were.
*/
static int32
own_request_areas()
{
	int32 count = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strcmp(info.name, kServerAreaName) == 0
			|| strcmp(info.name, kKernelAreaName) == 0) {
			delete_area(info.area);
			count++;
		}
	}
	return count;
}


/*!	The data go to the server that has registered the file system, not to
	whoever owns the request port: any team can make itself the owner of
	any port. With the request ports of the server owned by this program, a
	write that needs an area must fail, and no mapping may appear here.
	The ports are given back afterwards, and writing works again.
*/
static void
test_port_owner()
{
	static const size_t kSize = 256 * 1024;
	static const int32 kMaxPorts = 64;

	team_id server = -1;
	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (is_server(team)) {
			server = team.team;
			break;
		}
	}

	char path[B_PATH_NAME_LENGTH];
	long_path(path, sizeof(path), "owner", 0);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	uint8* data = (uint8*)malloc(kSize);
	uint8* readBack = (uint8*)malloc(kSize);
	if (server < 0 || fd < 0 || data == NULL || readBack == NULL) {
		fail("port owner: cannot prepare (server %d, file: %s)", (int)server,
			fd < 0 ? strerror(errno) : "ok");
		if (fd >= 0)
			close(fd);
		free(data);
		free(readBack);
		return;
	}
	fill(data, kSize, 77);

	if (pwrite(fd, data, kSize, 0) != (ssize_t)kSize) {
		fail("port owner: writing %d bytes before anything was changed: %s",
			(int)kSize, strerror(errno));
	}

	// the ports the kernel writes the requests to
	port_id ports[kMaxPorts];
	int32 portCount = 0;
	port_info portInfo;
	int32 portCookie = 0;
	while (get_next_port_info(server, &portCookie, &portInfo) == B_OK
		&& portCount < kMaxPorts) {
		if (strcmp(portInfo.name, "port owner port") == 0)
			ports[portCount++] = portInfo.port;
	}
	if (portCount == 0)
		fail("port owner: the server team %d has no request port", (int)server);

	int32 taken = 0;
	for (int32 i = 0; i < portCount; i++) {
		if (set_port_owner(ports[i], getpid()) == B_OK)
			taken++;
	}

	int32 refused = 0;
	int32 written = 0;
	int32 mapped = own_request_areas();
	if (taken == portCount) {
		for (int32 i = 0; i < 5; i++) {
			errno = 0;
			const ssize_t result = pwrite(fd, data, kSize, 0);
			if (result < 0)
				refused++;
			else
				written++;
			mapped += own_request_areas();
		}
	}
	const int lastError = errno;

	// give them back, whatever has happened
	int32 returned = 0;
	for (int32 i = 0; i < portCount; i++) {
		if (set_port_owner(ports[i], server) == B_OK)
			returned++;
	}

	if (taken != portCount || returned != portCount) {
		fail("port owner: %d request ports, %d taken, %d given back",
			(int)portCount, (int)taken, (int)returned);
	} else if (refused != 5 || written != 0 || mapped != 0) {
		fail("port owner: with the %d request ports of the server owned by "
			"this program, %d of 5 writes were refused, %d went through, %d "
			"mappings of request data appeared in this team", (int)portCount,
			(int)refused, (int)written, (int)mapped);
	} else {
		printf("ok: with the %d request ports of the server (team %d) owned "
			"by this program, 5 of 5 writes of %d bytes were refused (%s), "
			"no mapping of request data appeared in this team\n",
			(int)portCount, (int)server, (int)kSize, strerror(lastError));
	}

	// and it works again
	fill(data, kSize, 78);
	const ssize_t again = pwrite(fd, data, kSize, 0);
	const ssize_t bytesRead = pread(fd, readBack, kSize, 0);
	if (again != (ssize_t)kSize || bytesRead != (ssize_t)kSize
		|| memcmp(data, readBack, kSize) != 0) {
		fail("port owner: with the ports given back, writing %d bytes "
			"returned %d, reading them back %d%s", (int)kSize, (int)again,
			(int)bytesRead, bytesRead == (ssize_t)kSize ? ", other data" : "");
	} else {
		printf("ok: with the ports given back, %d bytes are written and "
			"read back\n", (int)kSize);
	}

	close(fd);
	unlink(path);
	free(data);
	free(readBack);
}


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "Usage: %s <directory of a userlandfs volume>\n",
			argv[0]);
		return 2;
	}
	sDirectory = argv[1];
	setvbuf(stdout, NULL, _IOLBF, 0);

	// there must be a server, or the directory is not what we want
	bool server = false;
	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (is_server(team)) {
			server = true;
			break;
		}
	}
	if (!server) {
		printf("FAILED: no userlandfs_server is running\n");
		return 1;
	}

	static const size_t kSizes[] = {
		1, 100, B_PAGE_SIZE - 1, B_PAGE_SIZE, B_PAGE_SIZE + 1, 65536,
		1024 * 1024 + 13, 3 * 1024 * 1024
	};
	for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++)
		test_file(i, kSizes[i]);

	test_attribute();
	test_symlink();
	test_directory();
	fflush(stdout);

	if (sFailures != 0) {
		printf("FAILED: %d checks of the data failed\n", sFailures);
		return 1;
	}

	test_refusal();
	if (geteuid() == 0)
		test_port_owner();
	else
		printf("not root: the check with the request ports is skipped\n");

	if (sFailures != 0) {
		printf("FAILED: %d checks failed\n", sFailures);
		return 1;
	}

	printf("PASSED: the data of the requests arrive, and every request for "
		"their areas was refused\n");
	return 0;
}

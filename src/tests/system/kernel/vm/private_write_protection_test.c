/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * private_write_protection_test: changing the protection of a writable area
 * to another writable protection must not make the pages of lower caches
 * writable.
 *
 * A page that an area maps from a lower cache (the file cache under a
 * private file mapping, or the cache shared with the other process after
 * fork()) is mapped read-only, so that the first write faults and gets the
 * area a copy of its own. set_area_protection() from one writable protection
 * to another, such as read/write to read/write/execute, used to remap all
 * pages of the area with the new protection, including those. A write then
 * went to the lower cache's page:
 *  - through a private mapping, into the file cache, even of a file opened
 *    read-only: every reader of the file saw the change;
 *  - after fork(), into the memory of the other process.
 *
 * The test does both, each in both directions (adding and removing execute
 * permission), and checks that the file, as read() and a new shared mapping
 * in another process see it, and the other process' memory are unchanged,
 * and that the writer still sees what it wrote.
 *
 * usage: private_write_protection_test [directory]
 *   directory  where the test file is made, /tmp by default
 * Exit status: 0 passed, 1 failed, 2 the test could not be run.
 */


#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>


#define TEST_PAGES	4

#define RW	(B_READ_AREA | B_WRITE_AREA)
#define RWX	(B_READ_AREA | B_WRITE_AREA | B_EXECUTE_AREA)


static int sFailures;
static char sPath[B_PATH_NAME_LENGTH];


static void
fail(const char* format, ...)
{
	va_list args;

	va_start(args, format);
	printf("FAIL: ");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	sFailures++;
}


static const char*
protection_name(uint32 protection)
{
	return protection == RWX ? "rwx" : "rw-";
}


/*!	Returns how many of the pages at \a memory do not start with \a value. */
static int
count_other(const volatile char* memory, char value)
{
	int page;
	int count = 0;

	for (page = 0; page < TEST_PAGES; page++) {
		if (memory[page * B_PAGE_SIZE] != value)
			count++;
	}

	return count;
}


static int
make_file(char fill)
{
	char buffer[B_PAGE_SIZE];
	int page;
	int fd = open(sPath, O_RDWR | O_CREAT | O_TRUNC, 0644);

	if (fd < 0)
		return -1;

	memset(buffer, fill, sizeof(buffer));
	for (page = 0; page < TEST_PAGES; page++) {
		if (write(fd, buffer, sizeof(buffer)) != (ssize_t)sizeof(buffer)) {
			close(fd);
			return -1;
		}
	}

	fsync(fd);
	close(fd);
	return 0;
}


/*!	Reads the file with read() and returns how many pages do not start with
	\a value.
*/
static int
read_file_other(char value)
{
	char buffer[B_PAGE_SIZE];
	int page;
	int count = 0;
	int fd = open(sPath, O_RDONLY);

	if (fd < 0)
		return TEST_PAGES;

	for (page = 0; page < TEST_PAGES; page++) {
		if (pread(fd, buffer, sizeof(buffer), (off_t)page * B_PAGE_SIZE)
				!= (ssize_t)sizeof(buffer)
			|| buffer[0] != value) {
			count++;
		}
	}

	close(fd);
	return count;
}


/*!	Lets another process map the file shared and returns how many pages
	do not start with \a value there.
*/
static int
other_process_file_other(char value)
{
	int status;
	pid_t child;

	fflush(stdout);
	child = fork();
	if (child < 0)
		return TEST_PAGES;

	if (child == 0) {
		int fd = open(sPath, O_RDONLY);
		const char* memory;

		if (fd < 0)
			_exit(TEST_PAGES);
		memory = (const char*)mmap(NULL, TEST_PAGES * B_PAGE_SIZE, PROT_READ,
			MAP_SHARED, fd, 0);
		if (memory == MAP_FAILED)
			_exit(TEST_PAGES);
		_exit(count_other(memory, value));
	}

	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return TEST_PAGES;
	return WEXITSTATUS(status);
}


/*!	A private mapping of a file opened read-only: read the pages, change the
	area's protection from \a from to \a to, write.
*/
static void
test_private_file(uint32 from, uint32 to)
{
	char name[64];
	int failuresBefore = sFailures;
	int fd;
	int page;
	int other;
	volatile char* memory;
	status_t status;

	snprintf(name, sizeof(name), "private file mapping, %s to %s",
		protection_name(from), protection_name(to));

	if (make_file('F') != 0) {
		fail("%s: creating %s failed: %s", name, sPath, strerror(errno));
		return;
	}

	fd = open(sPath, O_RDONLY);
	if (fd < 0) {
		fail("%s: opening %s failed: %s", name, sPath, strerror(errno));
		return;
	}

	memory = (volatile char*)mmap(NULL, TEST_PAGES * B_PAGE_SIZE,
		PROT_READ | PROT_WRITE | (from == RWX ? PROT_EXEC : 0), MAP_PRIVATE,
		fd, 0);
	close(fd);
	if (memory == MAP_FAILED) {
		fail("%s: mmap() failed: %s", name, strerror(errno));
		return;
	}

	/* map the pages of the file cache */
	if (count_other(memory, 'F') != 0)
		fail("%s: the mapping does not show the file", name);

	status = set_area_protection(area_for((void*)memory), to);
	if (status != B_OK) {
		fail("%s: set_area_protection() failed: %s", name, strerror(status));
		munmap((void*)memory, TEST_PAGES * B_PAGE_SIZE);
		return;
	}

	for (page = 0; page < TEST_PAGES; page++)
		memory[page * B_PAGE_SIZE] = 'W';

	if (count_other(memory, 'W') != 0)
		fail("%s: the writer does not see what it wrote", name);

	other = read_file_other('F');
	if (other != 0) {
		fail("%s: read() of the file shows %d of %d pages changed", name,
			other, TEST_PAGES);
	}

	other = other_process_file_other('F');
	if (other != 0) {
		fail("%s: a shared mapping in another process shows %d of %d pages "
			"changed", name, other, TEST_PAGES);
	}

	munmap((void*)memory, TEST_PAGES * B_PAGE_SIZE);

	printf("%s: %s\n", name, sFailures == failuresBefore ? "passed" : "FAILED");
	fflush(stdout);
}


/*!	Memory shared copy-on-write with a child after fork(): \a parentWrites
	says which side changes its area's protection from \a from to \a to and
	writes; the other side must keep its memory.
*/
static void
test_fork(uint32 from, uint32 to, int parentWrites)
{
	char name[96];
	int failuresBefore = sFailures;
	int toChild[2];
	int toParent[2];
	int page;
	int status;
	char token = 0;
	pid_t child;
	area_id area;
	void* address;
	volatile char* memory;

	snprintf(name, sizeof(name), "fork, %s changes %s to %s",
		parentWrites ? "parent" : "child", protection_name(from),
		protection_name(to));

	area = create_area("private_write_protection", &address, B_ANY_ADDRESS,
		TEST_PAGES * B_PAGE_SIZE, B_NO_LOCK, from);
	if (area < 0) {
		fail("%s: create_area() failed: %s", name, strerror(area));
		return;
	}
	memory = (volatile char*)address;
	for (page = 0; page < TEST_PAGES; page++)
		memory[page * B_PAGE_SIZE] = 'O';

	if (pipe(toChild) != 0 || pipe(toParent) != 0) {
		fail("%s: pipe() failed: %s", name, strerror(errno));
		delete_area(area);
		return;
	}

	fflush(stdout);
	child = fork();
	if (child < 0) {
		fail("%s: fork() failed: %s", name, strerror(errno));
		delete_area(area);
		return;
	}

	if (child == 0) {
		int result = 0;

		close(toChild[1]);
		close(toParent[0]);

		/* map the pages, which are in the cache both now share */
		if (count_other(memory, 'O') != 0)
			result |= 1;

		if (!parentWrites) {
			if (set_area_protection(area_for((void*)memory), to) != B_OK)
				result |= 2;
			for (page = 0; page < TEST_PAGES; page++)
				memory[page * B_PAGE_SIZE] = 'W';
			if (count_other(memory, 'W') != 0)
				result |= 4;
		}

		/* tell the parent, then wait for it */
		write(toParent[1], &token, 1);
		read(toChild[0], &token, 1);

		if (parentWrites && count_other(memory, 'O') != 0)
			result |= 8;

		_exit(result);
	}

	close(toChild[0]);
	close(toParent[1]);

	if (count_other(memory, 'O') != 0)
		fail("%s: the parent lost its memory at fork()", name);

	if (parentWrites) {
		status_t error = set_area_protection(area, to);
		if (error != B_OK) {
			fail("%s: set_area_protection() failed: %s", name,
				strerror(error));
		}
		for (page = 0; page < TEST_PAGES; page++)
			memory[page * B_PAGE_SIZE] = 'W';
		if (count_other(memory, 'W') != 0)
			fail("%s: the parent does not see what it wrote", name);
	}

	read(toParent[0], &token, 1);

	if (!parentWrites && count_other(memory, 'O') != 0) {
		fail("%s: the child's write changed %d of %d pages of the parent",
			name, count_other(memory, 'O'), TEST_PAGES);
	}

	write(toChild[1], &token, 1);
	close(toChild[1]);
	close(toParent[0]);

	if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
		fail("%s: the child did not exit normally", name);
	} else {
		status = WEXITSTATUS(status);
		if ((status & 1) != 0)
			fail("%s: the child did not get the parent's memory", name);
		if ((status & 2) != 0)
			fail("%s: set_area_protection() failed in the child", name);
		if ((status & 4) != 0)
			fail("%s: the child does not see what it wrote", name);
		if ((status & 8) != 0)
			fail("%s: the parent's write changed the child's memory", name);
	}

	delete_area(area);

	printf("%s: %s\n", name, sFailures == failuresBefore ? "passed" : "FAILED");
	fflush(stdout);
}


int
main(int argc, char** argv)
{
	snprintf(sPath, sizeof(sPath), "%s/private_write_protection_test.%d",
		argc > 1 ? argv[1] : "/tmp", (int)getpid());

	if (make_file('F') != 0) {
		printf("cannot create %s: %s\n", sPath, strerror(errno));
		return 2;
	}

	test_private_file(RW, RWX);
	test_private_file(RWX, RW);
	test_fork(RW, RWX, 1);
	test_fork(RWX, RW, 1);
	test_fork(RW, RWX, 0);
	test_fork(RWX, RW, 0);

	unlink(sPath);

	printf("private_write_protection_test: %s\n",
		sFailures == 0 ? "PASSED" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}

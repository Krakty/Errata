/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


#include "FileWriteTests.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <KernelExport.h>
#include <NodeMonitor.h>

#include <syscalls.h>

#include "Test.h"


/*!	Tests writes from the kernel to files. The files are given by the one
	who runs the test: kTestDirectory "/0" to "/7", usually symbolic links to
	a file on each file system to be tested. They must exist and be empty.
	Those that do not exist are skipped.
*/
static const char* const kTestDirectory = "/var/tmp/kernel_write_test";


class FileWriteTest : public StandardTestDelegate {
public:
	FileWriteTest()
	{
	}

	/*!	Writing no bytes returns 0 and changes nothing, wherever the write
		is to happen. Calls from userland end before the file system's write
		hook is called, _kern_write() passes them on.
	*/
	bool TestZeroLength(TestContext& context)
	{
		int tested = 0;
		int failures = 0;
		for (int i = 0; i < 8; i++) {
			char path[B_PATH_NAME_LENGTH];
			snprintf(path, sizeof(path), "%s/%d", kTestDirectory, i);
			int fd = _kern_open(-1, path, O_RDWR, 0);
			if (fd < 0)
				continue;

			tested++;
			failures += _TestZeroLength(context, fd, path);
			_kern_close(fd);
		}

		context.Print("zero length writes: %d files tested, %d checks "
			"failed\n", tested, failures);
		TEST_ASSERT_PRINT(tested > 0, "no file in %s", kTestDirectory);
		TEST_ASSERT(failures == 0);
		return true;
	}

private:
	/*!	Returns the number of failed checks; all files are to be tested. */
	int _TestZeroLength(TestContext& context, int fd, const char* path)
	{
		char buffer[4] = { 'a', 'b', 'c', 'd' };
		int failures = 0;

		ssize_t bytes = _kern_write(fd, 0, buffer, 0);
		if (bytes != 0) {
			context.Print("%s: 0 bytes to the empty file: %s\n", path,
				strerror(bytes));
			failures++;
		}

		bytes = _kern_write(fd, 0, buffer, 3);
		if (bytes != 3) {
			context.Print("%s: 3 bytes: %s\n", path, strerror(bytes));
			return failures + 1;
		}

		static const off_t kPositions[] = { -1, 0, 1, 3, 100, 70000 };
		for (size_t i = 0; i < B_COUNT_OF(kPositions); i++) {
			bytes = _kern_write(fd, kPositions[i], buffer, 0);
			if (bytes != 0) {
				context.Print("%s: 0 bytes at %" B_PRIdOFF ": %" B_PRIdSSIZE
					" (%s)\n", path, kPositions[i], bytes, strerror(bytes));
				failures++;
			}

			struct stat st;
			status_t status = _kern_read_stat(fd, NULL, false, &st,
				sizeof(st));
			if (status != B_OK || st.st_size != 3) {
				context.Print("%s: size after 0 bytes at %" B_PRIdOFF ": %"
					B_PRIdOFF " (%s)\n", path, kPositions[i], st.st_size,
					strerror(status));
				failures++;

				// back to 3 bytes for the next position
				st.st_size = 3;
				_kern_write_stat(fd, NULL, false, &st, sizeof(st),
					B_STAT_SIZE);
			}
		}

		return failures;
	}
};


TestSuite*
create_file_write_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("file_write");

	ADD_STANDARD_TEST(suite, FileWriteTest, TestZeroLength);

	return suite;
}

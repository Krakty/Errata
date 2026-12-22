/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	Accesses to file mappings past the end of the file. POSIX wants SIGBUS
	with BUS_ADRERR for an access to a whole page past the end of the mapped
	file, for shared and private mappings alike. A page of a private mapping
	that was copied before the file shrank stays accessible, and the partial
	last page of a file reads zeroes past its end.
*/


#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const char* kFileName = "/tmp/mmap_eof_test_file";
static const int kExitSigbus = 10;
static const int kExitOtherSignal = 11;
static const int kExitNoFault = 12;
static const int kExitWrongData = 13;
static const int kExitSetupFailed = 14;

static int sFailures = 0;


static void
signal_handler(int signal, siginfo_t* info, void*)
{
	if (signal == SIGBUS && info->si_code == BUS_ADRERR)
		_exit(kExitSigbus);
	_exit(kExitOtherSignal);
}


static int
create_file(size_t size)
{
	int fd = open(kFileName, O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0)
		_exit(kExitSetupFailed);
	char* buffer = (char*)malloc(size);
	memset(buffer, 0xdd, size);
	if (write(fd, buffer, size) != (ssize_t)size)
		_exit(kExitSetupFailed);
	free(buffer);
	return fd;
}


static volatile char*
map(int fd, size_t size, int flags)
{
	void* address = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, fd, 0);
	if (address == MAP_FAILED)
		_exit(kExitSetupFailed);
	return (volatile char*)address;
}


static void
truncate_to(int fd, off_t size)
{
	if (ftruncate(fd, size) != 0)
		_exit(kExitSetupFailed);
}


// #pragma mark - cases, each run in a child


static void
shared_write_after_truncate()
{
	int fd = create_file(2048);
	volatile char* address = map(fd, B_PAGE_SIZE, MAP_SHARED);
	truncate_to(fd, 0);
	address[0] = 42;
}


static void
private_read_after_truncate()
{
	int fd = create_file(2048);
	volatile char* address = map(fd, B_PAGE_SIZE, MAP_PRIVATE);
	truncate_to(fd, 0);
	(void)address[0];
}


static void
private_write_after_truncate()
{
	int fd = create_file(2048);
	volatile char* address = map(fd, B_PAGE_SIZE, MAP_PRIVATE);
	truncate_to(fd, 0);
	address[0] = 42;
}


static void
private_mapping_longer_than_file()
{
	// a page and a half of file, three pages of mapping
	int fd = create_file(B_PAGE_SIZE + B_PAGE_SIZE / 2);
	volatile char* address = map(fd, 3 * B_PAGE_SIZE, MAP_PRIVATE);

	// the partial page reads zeroes past the end of the file
	if (address[B_PAGE_SIZE] != (char)0xdd
		|| address[B_PAGE_SIZE + B_PAGE_SIZE / 2] != 0) {
		_exit(kExitWrongData);
	}
	(void)address[2 * B_PAGE_SIZE];
}


static void
private_copied_page_survives_truncate()
{
	int fd = create_file(2 * B_PAGE_SIZE);
	volatile char* address = map(fd, 2 * B_PAGE_SIZE, MAP_PRIVATE);
	address[0] = 42;
		// the first page is now a private copy
	truncate_to(fd, 0);
	if (address[0] != 42 || address[1] != (char)0xdd)
		_exit(kExitWrongData);
	(void)address[B_PAGE_SIZE];
}


static void
private_after_fork()
{
	// After fork() the area's caches are a chain: the copies of both teams
	// above the one holding the private copies, above the file's cache.
	int fd = create_file(2 * B_PAGE_SIZE);
	volatile char* address = map(fd, 2 * B_PAGE_SIZE, MAP_PRIVATE);
	address[0] = 42;
	pid_t child = fork();
	if (child < 0)
		_exit(kExitSetupFailed);
	if (child != 0) {
		int status;
		waitpid(child, &status, 0);
		_exit(WIFEXITED(status) ? WEXITSTATUS(status) : kExitOtherSignal);
	}

	truncate_to(fd, 0);
	if (address[0] != 42)
		_exit(kExitWrongData);
	(void)address[B_PAGE_SIZE];
}


static void
syscall_into_page_past_end()
{
	// The kernel must fail the copy with EFAULT, not panic or fill in zeroes.
	int fd = create_file(2048);
	volatile char* address = map(fd, B_PAGE_SIZE, MAP_PRIVATE);
	truncate_to(fd, 0);

	int pipeFDs[2];
	if (pipe(pipeFDs) != 0)
		_exit(kExitSetupFailed);
	ssize_t written = write(pipeFDs[1], (const void*)address, 16);
	if (written < 0 && errno == EFAULT)
		_exit(0);
	_exit(kExitWrongData);
}


// #pragma mark -


static void
run(const char* name, void (*function)(), int expected)
{
	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		exit(1);
	}
	if (child == 0) {
		struct sigaction action = {};
		action.sa_sigaction = signal_handler;
		action.sa_flags = SA_SIGINFO;
		sigaction(SIGBUS, &action, NULL);
		sigaction(SIGSEGV, &action, NULL);
		function();
		_exit(kExitNoFault);
	}

	int status;
	waitpid(child, &status, 0);
	int result = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	const char* text;
	switch (result) {
		case kExitSigbus: text = "SIGBUS"; break;
		case kExitOtherSignal: text = "another signal"; break;
		case kExitNoFault: text = "no fault"; break;
		case kExitWrongData: text = "wrong data"; break;
		case kExitSetupFailed: text = "setup failed"; break;
		case 0: text = "EFAULT"; break;
		default: text = "killed"; break;
	}
	bool ok = result == expected;
	printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, text);
	if (!ok)
		sFailures++;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);

	run("shared write after truncate", shared_write_after_truncate,
		kExitSigbus);
	run("private read after truncate", private_read_after_truncate,
		kExitSigbus);
	run("private write after truncate", private_write_after_truncate,
		kExitSigbus);
	run("private mapping longer than the file",
		private_mapping_longer_than_file, kExitSigbus);
	run("private copied page survives truncate",
		private_copied_page_survives_truncate, kExitSigbus);
	run("private mapping after fork", private_after_fork, kExitSigbus);
	run("syscall into a page past the end", syscall_into_page_past_end, 0);

	unlink(kFileName);
	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Memory obtained with sbrk() must be usable.

	sbrk() grows the area of the program's data segment, which is a private
	mapping of the executable file. Since a page of a private file mapping
	past the end of the file raises SIGBUS, the pages sbrk() added behind the
	last page of the file could not be touched: the program was killed by
	the first access. Every case runs in a child process, so that this is
	reported and does not end the test:
	- every page of 64 pages from sbrk() is written and read back;
	- the same in a child forked after the sbrk(), which reads what the
	  parent wrote first, and after the parent of the area's cache has gone;
	- after the break was lowered and raised again;
	- with an munmap() of a page in the middle of what sbrk() returned.
	Prints one line per case; the exit status is 0 when all passed.
*/


#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


enum { kPages = 64, kPageSize = 4096 };

static int sFailures = 0;


static int
write_and_check(uint8_t* memory, int pages, uint8_t value)
{
	for (int i = 0; i < pages; i++)
		memory[(size_t)i * kPageSize + 17] = (uint8_t)(value + i);
	for (int i = 0; i < pages; i++) {
		if (memory[(size_t)i * kPageSize + 17] != (uint8_t)(value + i))
			return 1;
	}
	return 0;
}


static int
plain(void)
{
	uint8_t* memory = (uint8_t*)sbrk(kPages * kPageSize);
	if (memory == (void*)-1)
		return 10;
	return write_and_check(memory, kPages, 1);
}


static int
forked(void)
{
	uint8_t* memory = (uint8_t*)sbrk(kPages * kPageSize);
	if (memory == (void*)-1)
		return 10;
	// only the first half: the child faults the rest in itself
	if (write_and_check(memory, kPages / 2, 3) != 0)
		return 1;

	pid_t child = fork();
	if (child < 0)
		return 11;
	if (child == 0) {
		for (int i = 0; i < kPages / 2; i++) {
			if (memory[(size_t)i * kPageSize + 17] != (uint8_t)(3 + i))
				_exit(2);
		}
		_exit(write_and_check(memory, kPages, 5));
	}

	int status;
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return 3;
	if (WEXITSTATUS(status) != 0)
		return WEXITSTATUS(status);

	// the parent's own half is untouched, the rest is still fresh
	for (int i = 0; i < kPages / 2; i++) {
		if (memory[(size_t)i * kPageSize + 17] != (uint8_t)(3 + i))
			return 4;
	}
	return write_and_check(memory + (kPages / 2) * kPageSize, kPages / 2, 7);
}


static int
child_outlives_parent(void)
{
	uint8_t* memory = (uint8_t*)sbrk(kPages * kPageSize);
	if (memory == (void*)-1)
		return 10;

	int fds[2];
	if (pipe(fds) != 0)
		return 11;
	pid_t child = fork();
	if (child < 0)
		return 11;
	if (child == 0) {
		// the grandchild goes on after its parent has exited, when the
		// caches of the two have been merged
		pid_t grandchild = fork();
		if (grandchild != 0)
			_exit(grandchild < 0 ? 12 : 0);
		close(fds[0]);
		disable_debugger(1);
		usleep(200000);
		char result = (char)write_and_check(memory, kPages, 9);
		write(fds[1], &result, 1);
		_exit(0);
	}
	close(fds[1]);

	int status;
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status)
		|| WEXITSTATUS(status) != 0) {
		return 3;
	}
	char result = 5;
	if (read(fds[0], &result, 1) != 1)
		return 6;
		// the grandchild was killed
	return result;
}


static int
lowered_and_raised(void)
{
	uint8_t* memory = (uint8_t*)sbrk(kPages * kPageSize);
	if (memory == (void*)-1)
		return 10;
	if (write_and_check(memory, kPages, 11) != 0)
		return 1;
	if (sbrk(-(kPages / 2) * kPageSize) == (void*)-1)
		return 2;
	if (sbrk((kPages / 2) * kPageSize) != memory + (kPages / 2) * kPageSize)
		return 3;
	// what was given back and taken again is fresh memory
	for (int i = kPages / 2; i < kPages; i++) {
		if (memory[(size_t)i * kPageSize + 17] != 0)
			return 4;
	}
	return write_and_check(memory, kPages, 13);
}


static int
cut_in_the_middle(void)
{
	uint8_t* memory = (uint8_t*)sbrk(kPages * kPageSize);
	if (memory == (void*)-1)
		return 10;
	if (munmap(memory + (kPages / 2) * kPageSize, kPageSize) != 0)
		return 2;
	if (write_and_check(memory, kPages / 2, 15) != 0)
		return 1;
	return write_and_check(memory + (kPages / 2 + 1) * kPageSize,
		kPages / 2 - 1, 17);
}


static void
run_case(const char* name, int (*function)(void))
{
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		printf("FAIL %s: fork: %s\n", name, strerror(errno));
		sFailures++;
		return;
	}
	if (child == 0) {
		// a fault shall kill the child, not stop it in the debugger
		disable_debugger(1);
		_exit(function());
	}

	int status = 0;
	waitpid(child, &status, 0);
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		printf("PASS %s\n", name);
		return;
	}

	if (WIFSIGNALED(status))
		printf("FAIL %s: killed by signal %d\n", name, WTERMSIG(status));
	else
		printf("FAIL %s: step %d\n", name, WEXITSTATUS(status));
	sFailures++;
}


int
main(void)
{
	run_case("every page from sbrk() can be written and read", plain);
	run_case("a forked child and its parent use the pages", forked);
	run_case("a child whose parent has exited uses the pages",
		child_outlives_parent);
	run_case("pages are fresh after the break was lowered and raised",
		lowered_and_raised);
	run_case("pages on both sides of an unmapped page", cut_in_the_middle);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

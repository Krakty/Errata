/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	The argument and environment counts of load_image() and exec().

	Both syscalls take a flat buffer (two NULL terminated pointer arrays
	followed by the strings) and the two counts. The kernel checked that the
	arrays fit into the buffer with (argCount + envCount + 2) * sizeof(char*),
	computed as an int32: with both counts INT32_MAX the sum is 0, the check
	passed, and what the loop that validates and relocates the pointers did
	was left to the compiler. The kernel then used pointers from the buffer
	that it had not checked.

	RUN THIS ON A KERNEL WITH THE FIX ONLY. On a kernel without it the calls
	with the large counts may be accepted, and the kernel may then panic.

	Every call below must be refused with B_BAD_VALUE (B_TOO_MANY_ARGS for
	the buffer that is too large) and must not create a team. The pointers
	in the buffers only ever point into the buffer itself. A load_image()
	of /bin/true through libroot checks that a correct buffer is still
	accepted. Prints PASS or FAIL, exits 0 on PASS.
*/


#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>

#include <syscalls.h>
#include <user_runtime.h>


static int sChecks = 0;
static int sFailures = 0;


static void
check(const char* what, status_t result, status_t expected)
{
	sChecks++;
	if (result == expected)
		return;

	sFailures++;
	printf("FAIL: %s: got %" B_PRId32 " (%s), expected %" B_PRId32 " (%s)\n",
		what, result, strerror(result), expected, strerror(expected));

	// should the kernel have made a team of it, don't leave it behind
	if (result >= 0)
		kill_thread(result);
}


/*!	A buffer for one argument, "/bin/true", and no environment, laid out as
	the kernel expects it. Returns its size.
*/
static size_t
init_flat_args(char** buffer, size_t bufferSize)
{
	memset(buffer, 0, bufferSize);
	char* strings = (char*)(buffer + 3);
	strcpy(strings, "/bin/true");
	buffer[0] = strings;
	buffer[1] = NULL;
	buffer[2] = NULL;
	return (strings + strlen(strings) + 1) - (char*)buffer;
}


static status_t
try_load_image(char** buffer, size_t size, int32 argCount, int32 envCount)
{
	return _kern_load_image(buffer, size, argCount, envCount,
		B_NORMAL_PRIORITY, 0, -1, 0);
}


int
main()
{
	static char* buffer[64];
	size_t size = init_flat_args(buffer, sizeof(buffer));

	struct {
		int32		argCount;
		int32		envCount;
	} kCounts[] = {
		{ INT32_MAX, INT32_MAX },		// the sum and the terminators are 0
		{ INT32_MAX, INT32_MAX - 1 },
		{ INT32_MAX - 1, INT32_MAX },
		{ INT32_MAX, 0 },
		{ 1, INT32_MAX },
		{ INT32_MAX, 1 },
		{ 0x40000000, 0x40000000 },
		{ 0x20000000, 0x20000000 - 2 },	// times 8 is 0 in 32 bits
		{ 0x40000000, 0x40000000 - 2 },	// times 4 is 0 in 32 bits
		{ 1, -1 },
		{ -1, 1 },
		{ INT32_MIN, INT32_MIN },
		{ 2, 0 },						// more pointers than the buffer has
		{ 1, 1 },
	};

	for (size_t i = 0; i < sizeof(kCounts) / sizeof(kCounts[0]); i++) {
		char what[96];

		// the whole buffer, and only as much as one argument needs
		snprintf(what, sizeof(what), "load_image, counts %" B_PRId32 ", %"
			B_PRId32 ", whole buffer", kCounts[i].argCount,
			kCounts[i].envCount);
		init_flat_args(buffer, sizeof(buffer));
		// { 2, 0 } and { 1, 1 } fit into the whole buffer; they are refused
		// for the NULL where a string is expected
		check(what, try_load_image(buffer, sizeof(buffer),
			kCounts[i].argCount, kCounts[i].envCount), B_BAD_VALUE);

		snprintf(what, sizeof(what), "load_image, counts %" B_PRId32 ", %"
			B_PRId32 ", exact size", kCounts[i].argCount,
			kCounts[i].envCount);
		init_flat_args(buffer, sizeof(buffer));
		check(what, try_load_image(buffer, size, kCounts[i].argCount,
			kCounts[i].envCount), B_BAD_VALUE);

		// exec() copies the arguments the same way, and returns the error
		// before anything of the team is changed
		snprintf(what, sizeof(what), "exec, counts %" B_PRId32 ", %" B_PRId32,
			kCounts[i].argCount, kCounts[i].envCount);
		init_flat_args(buffer, sizeof(buffer));
		check(what, _kern_exec("/bin/true", buffer, size, kCounts[i].argCount,
			kCounts[i].envCount, 022), B_BAD_VALUE);
	}

	// a size of 0, and one beyond the limit
	init_flat_args(buffer, sizeof(buffer));
	check("load_image, size 0", try_load_image(buffer, 0, 1, 0), B_BAD_VALUE);
	check("load_image, size 0, large counts", try_load_image(buffer, 0,
		INT32_MAX, INT32_MAX), B_BAD_VALUE);
	check("load_image, size beyond the limit", try_load_image(buffer,
		MAX_PROCESS_ARGS_SIZE + 1, 1, 0), B_TOO_MANY_ARGS);

	// what is correct still works
	{
		const char* args[] = { "/bin/true", NULL };
		sChecks++;
		thread_id thread = load_image(1, args, (const char**)environ);
		if (thread < 0) {
			sFailures++;
			printf("FAIL: load_image(/bin/true): %s\n", strerror(thread));
		} else {
			status_t result = -1;
			resume_thread(thread);
			wait_for_thread(thread, &result);
			sChecks++;
			if (result != 0) {
				sFailures++;
				printf("FAIL: /bin/true returned %" B_PRId32 "\n", result);
			}
		}
	}

	printf("%d checks, %d failed\n", sChecks, sFailures);
	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

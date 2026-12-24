/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	A syscall number that is out of range has to be refused with
	B_BAD_VALUE. On arm64 the number is the immediate of the svc instruction,
	and the kernel used it as an index into its syscall table before checking
	it. What it read there as the number of parameters is whatever follows
	the table in memory, so a single number may well get the right answer
	by chance. The test therefore also tries every number from 0x400 on
	(far above any real syscall): without the check the kernel either
	faults or refuses some of them with another error.

	Only arm64 has a case so far; elsewhere the program reports that and
	exits 0. Exits 0 when every case passes.
*/


#include <stdio.h>
#include <string.h>

#include <OS.h>


#ifdef __aarch64__

#define DEFINE_INVALID_SYSCALL(name, number) \
	static long \
	name() \
	{ \
		register long x0 __asm__("x0") = 0; \
		__asm__ volatile("svc #" #number \
			: "+r"(x0) \
			: \
			: "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", \
				"x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", \
				"cc"); \
		return x0; \
	}

DEFINE_INVALID_SYSCALL(syscall_0x1000, 0x1000)
DEFINE_INVALID_SYSCALL(syscall_0x7fff, 0x7fff)
DEFINE_INVALID_SYSCALL(syscall_0xffff, 0xffff)



static const uint32 kFirstSweptNumber = 0x400;
static const uint32 kSweptNumberCount = 0x10000 - kFirstSweptNumber;


/*!	Calls every syscall number from kFirstSweptNumber to 0xffff through
	generated "svc #number; ret" stubs. Returns the number of wrong results,
	or -1 if the stubs could not be set up.
*/
static int
sweep()
{
	size_t size = (kSweptNumberCount * 2 * sizeof(uint32) + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	uint32* code;
	area_id area = create_area("svc stubs", (void**)&code, B_ANY_ADDRESS,
		size, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area < 0) {
		printf("sweep: create_area(): %s\n", strerror(area));
		return -1;
	}

	for (uint32 i = 0; i < kSweptNumberCount; i++) {
		code[2 * i] = 0xd4000001 | ((kFirstSweptNumber + i) << 5);
			// svc #number
		code[2 * i + 1] = 0xd65f03c0;
			// ret
	}

	status_t status = set_area_protection(area,
		B_READ_AREA | B_EXECUTE_AREA);
	if (status != B_OK) {
		printf("sweep: set_area_protection(): %s\n", strerror(status));
		delete_area(area);
		return -1;
	}
	__builtin___clear_cache((char*)code, (char*)code + size);

	int failures = 0;
	for (uint32 i = 0; i < kSweptNumberCount; i++) {
		long (*stub)() = (long (*)())(code + 2 * i);
		long result = stub();
		if ((status_t)result != B_BAD_VALUE) {
			if (failures++ < 8) {
				printf("svc #%#x: FAILED (%#lx)\n",
					(unsigned)(kFirstSweptNumber + i), result);
			}
		}
	}

	delete_area(area);
	return failures;
}

#endif	// __aarch64__


int
main()
{
#ifdef __aarch64__
	int failures = 0;
	struct {
		const char*	name;
		long		(*function)();
	} cases[] = {
		{ "svc #0x1000", syscall_0x1000 },
		{ "svc #0x7fff", syscall_0x7fff },
		{ "svc #0xffff", syscall_0xffff }
	};

	for (size_t i = 0; i < B_COUNT_OF(cases); i++) {
		// said before the call: if the kernel does not survive it, the log
		// shows which one
		printf("%s...\n", cases[i].name);
		fflush(stdout);
		long result = cases[i].function();
		bool ok = (status_t)result == B_BAD_VALUE;
		printf("%s: %s (%#lx)\n", cases[i].name, ok ? "passed" : "FAILED",
			result);
		if (!ok)
			failures++;
	}

	printf("svc #%#x to #0xffff...\n", (unsigned)kFirstSweptNumber);
	fflush(stdout);
	int wrong = sweep();
	printf("svc #%#x to #0xffff: %s (%d wrong)\n",
		(unsigned)kFirstSweptNumber, wrong == 0 ? "passed" : "FAILED", wrong);
	if (wrong != 0)
		failures++;

	printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
#else
	printf("skipped: no case for this architecture\n");
	return 0;
#endif
}

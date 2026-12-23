/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	A syscall number that is out of range has to be refused with
	B_BAD_VALUE. On arm64 the number is the immediate of the svc instruction,
	and the kernel used it as an index into its syscall table before checking
	it: the system does not survive this test there without the check.

	Only arm64 has a case so far; elsewhere the program reports that and
	exits 0. Exits 0 when every case passes.
*/


#include <stdio.h>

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

	printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
#else
	printf("skipped: no case for this architecture\n");
	return 0;
#endif
}

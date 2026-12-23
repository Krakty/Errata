/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	get_cpuid() has to ask the CPU it is given. Leaf 1 holds the CPU's
	initial APIC ID, which is different for every CPU: the test learns each
	CPU's by running there, then asks for all of them from one CPU.

	libroot's x86_64 version executed CPUID wherever the caller happened to
	run and ignored the CPU number, so every CPU appeared to be the caller's
	own; it also took any CPU number.

	Prints PASS, FAIL or SKIPPED and exits with status 0, 1 or 0.
*/


#include <OS.h>

#include <stdio.h>
#include <string.h>

#include <cpuid.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


static const int32 kMaxCPUs = 256;


static bool
run_on(int32 cpu)
{
	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	mask[cpu / 32] |= 1u << (cpu % 32);
	return _kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask))
		== B_OK;
}


static uint32
current_apic_id()
{
	unsigned int eax, ebx, ecx, edx;
	__cpuid(1, eax, ebx, ecx, edx);
	return ebx >> 24;
}


int
main()
{
	system_info systemInfo;
	get_system_info(&systemInfo);
	int32 count = systemInfo.cpu_count;
	if (count < 2 || count > kMaxCPUs) {
		printf("SKIPPED: needs 2 to %d CPUs, has %d\n", (int)kMaxCPUs,
			(int)count);
		return 0;
	}

	uint32 expected[kMaxCPUs];
	for (int32 cpu = 0; cpu < count; cpu++) {
		if (!run_on(cpu)) {
			printf("SKIPPED: can't run on CPU %d\n", (int)cpu);
			return 0;
		}
		expected[cpu] = current_apic_id();
		if (current_apic_id() != expected[cpu]) {
			printf("SKIPPED: the thread does not stay on CPU %d\n", (int)cpu);
			return 0;
		}
		for (int32 other = 0; other < cpu; other++) {
			if (expected[other] == expected[cpu]) {
				printf("SKIPPED: CPUs %d and %d have the same APIC ID %u\n",
					(int)other, (int)cpu, (unsigned)expected[cpu]);
				return 0;
			}
		}
	}

	int32 failures = 0;
	const int32 from[2] = { 0, count - 1 };
	for (int32 i = 0; i < 2; i++) {
		if (!run_on(from[i])) {
			printf("SKIPPED: can't run on CPU %d\n", (int)from[i]);
			return 0;
		}
		for (int32 cpu = 0; cpu < count; cpu++) {
			cpuid_info info;
			memset(&info, 0xff, sizeof(info));
			status_t status = get_cpuid(&info, 1, cpu);
			uint32 id = info.regs.ebx >> 24;
			if (status != B_OK || id != expected[cpu]) {
				printf("from CPU %d: get_cpuid(1, CPU %d): %s, APIC ID %u, "
					"expected %u\n", (int)from[i], (int)cpu,
					strerror(status), (unsigned)id, (unsigned)expected[cpu]);
				failures++;
			}
		}
	}

	cpuid_info info;
	status_t status = get_cpuid(&info, 1, count);
	if (status == B_OK) {
		printf("get_cpuid(1, CPU %d) succeeded with %d CPUs\n", (int)count,
			(int)count);
		failures++;
	}

	printf("%s: %d CPUs, APIC IDs", failures == 0 ? "PASS" : "FAIL",
		(int)count);
	for (int32 cpu = 0; cpu < count; cpu++)
		printf(" %u", (unsigned)expected[cpu]);
	printf("\n");
	return failures == 0 ? 0 : 1;
}

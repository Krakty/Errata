/*
 * Copyright 2014, Paweł Dziepak, pdziepak@quarnos.org.
 * Copyright 2003-2004, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include <OS.h>

#include <syscalls.h>


status_t
get_cpuid(cpuid_info* info, uint32 eax, uint32 cpuNum)
{
	// The answer has to come from the CPU asked for (the APIC ID and the
	// topology and cache leaves differ between CPUs), and only the kernel
	// can execute CPUID on a given one.
	return _kern_get_cpuid(info, eax, cpuNum);
}


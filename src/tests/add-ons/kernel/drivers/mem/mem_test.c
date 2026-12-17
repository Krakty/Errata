/*
 * SPDX-License-Identifier: MIT
 *
 * Tests /dev/misc/mem and the memory ioctls of /dev/misc/poke: the BIOS
 * area and the ACPI tables can be read, RAM the kernel manages is refused,
 * invalid offsets, physical addresses beyond what the CPU can address and
 * bad user buffers fail cleanly, and poke maps only for the caller.
 *
 * usage: mem_test [<physical address of shared memory> <pattern>]
 *
 * With the optional arguments, device memory is tested too: the memory
 * (BAR 2 of a QEMU ivshmem-plain, say) must start with "HOST-", and the
 * pattern is written at offset 8195, for the host to check. Must be run as
 * root, on x86. Prints one line per check, "PASS" or "FAIL", and a summary;
 * exits with 1 if a check failed.
 */
#include <OS.h>
#include <Drivers.h>
#include <poke.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef B_KERNEL_READ_AREA
#define B_KERNEL_READ_AREA 16
#define B_KERNEL_WRITE_AREA 32
#endif

static int sFailed = 0;
static int sChecks = 0;

static void
check(int ok, const char* what, const char* detail)
{
	sChecks++;
	if (!ok)
		sFailed++;
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail ? ": " : "",
		detail ? detail : "");
}

static const char*
result(ssize_t r)
{
	static char buffer[64];
	if (r < 0)
		snprintf(buffer, sizeof(buffer), "-1 errno %d (%s)", errno,
			strerror(errno));
	else
		snprintf(buffer, sizeof(buffer), "%zd", r);
	return buffer;
}

/* maps physical memory through poke, as an independent reference */
static void*
poke_map(int poke, phys_addr_t address, size_t size, area_id* area)
{
	mem_map_args args = {};
	args.signature = POKE_SIGNATURE;
	args.name = "mem_test";
	args.physical_address = address;
	args.size = size;
	args.flags = B_ANY_ADDRESS;
	args.protection = B_READ_AREA | B_WRITE_AREA;
	if (ioctl(poke, POKE_MAP_MEMORY, &args, sizeof(args)) < 0 || args.area < 0)
		return NULL;
	*area = args.area;
	return args.address;
}

static int
checksum_ok(const uint8* data, size_t length)
{
	uint8 sum = 0;
	for (size_t i = 0; i < length; i++)
		sum += data[i];
	return sum == 0;
}

int
main(int argc, char** argv)
{
	if (argc != 1 && argc != 3) {
		fprintf(stderr, "usage: %s [shared-memory-physical-address pattern]\n",
			argv[0]);
		return 2;
	}
	phys_addr_t bar = argc == 3 ? strtoull(argv[1], NULL, 0) : 0;
	const char* pattern = argc == 3 ? argv[2] : NULL;
	char detail[256];

	// unbuffered, so that the checks before a kernel panic are seen
	setvbuf(stdout, NULL, _IONBF, 0);

	int mem = open("/dev/misc/mem", O_RDWR);
	int poke = open("/dev/misc/poke", O_RDWR);
	check(mem >= 0 && poke >= 0, "open /dev/misc/mem and /dev/misc/poke", NULL);
	if (mem < 0 || poke < 0)
		return 1;

	/* 1: the BIOS area, compared with poke's mapping, and the RSDP in it */
	static uint8 bios[0x20000];
	ssize_t r = pread(mem, bios, sizeof(bios), 0xe0000);
	check(r == (ssize_t)sizeof(bios), "read 0xe0000-0xfffff", result(r));
	area_id area;
	uint8* mapped = poke_map(poke, 0xe0000, sizeof(bios), &area);
	check(mapped != NULL && memcmp(mapped, bios, sizeof(bios)) == 0,
		"BIOS area matches the poke mapping", NULL);
	if (mapped != NULL) {
		mem_map_args args = {};
		args.signature = POKE_SIGNATURE;
		args.area = area;
		ioctl(poke, POKE_UNMAP_MEMORY, &args, sizeof(args));
	}
	uint32 rsdt = 0;
	uint64 xsdt = 0;
	int foundRsdp = 0;
	for (size_t i = 0; i + 36 <= sizeof(bios); i += 16) {
		if (memcmp(bios + i, "RSD PTR ", 8) == 0 && checksum_ok(bios + i, 20)) {
			memcpy(&rsdt, bios + i + 16, 4);
			if (bios[i + 15] >= 2)
				memcpy(&xsdt, bios + i + 24, 8);
			snprintf(detail, sizeof(detail), "at 0x%lx, RSDT 0x%x, XSDT 0x%llx",
				(unsigned long)(0xe0000 + i), rsdt, (unsigned long long)xsdt);
			foundRsdp = 1;
			break;
		}
	}
	check(foundRsdp, "ACPI RSDP found with a valid checksum",
		foundRsdp ? detail : NULL);

	/* 2: an ACPI table above 1 MB (firmware memory, not RAM the kernel
	   manages) */
	if (rsdt != 0) {
		uint8 header[36];
		r = pread(mem, header, sizeof(header), rsdt);
		uint32 length = 0;
		if (r == 36)
			memcpy(&length, header + 4, 4);
		uint8* table = length >= 36 && length < 65536 ? malloc(length) : NULL;
		ssize_t r2 = table != NULL ? pread(mem, table, length, rsdt) : -1;
		snprintf(detail, sizeof(detail), "signature %.4s, length %u, read %zd",
			header, length, r2);
		check(r == 36 && memcmp(header, "RSDT", 4) == 0
			&& r2 == (ssize_t)length && checksum_ok(table, length),
			"read the RSDT and check its checksum", detail);
		free(table);
	}

	/* 3: page 0 and a read across a page boundary below 1 MB */
	uint8 small[64];
	r = pread(mem, small, 16, 0);
	check(r == 16, "read 16 bytes at 0", result(r));
	r = pread(mem, small, 64, 0xfefe0);
	check(r == 64 && memcmp(small, bios + 0x1efe0, 64) == 0,
		"read across the page boundary at 0xff000", result(r));

	/* 4: RAM the kernel manages is refused, also when a read only reaches it */
	r = pread(mem, small, 16, 0x4000000);
	check(r < 0 && errno == EPERM, "read RAM at 64 MB is refused with EPERM",
		result(r));
	r = pread(mem, small, 64, 0xffff0);
	check(r < 0 && errno == EPERM,
		"read from 0xffff0 into RAM above 1 MB is refused", result(r));
	r = pwrite(mem, "x", 1, 0x4000000);
	check(r < 0 && errno == EPERM, "write RAM at 64 MB is refused with EPERM",
		result(r));

	/* 5: invalid offsets and sizes */
	r = pread(mem, small, 16, -4096);
	check(r < 0, "read at a negative offset fails", result(r));
	r = pread(mem, small, 16, 0x7ffffffffffffff8LL);
	check(r < 0, "read near the end of the offset range fails", result(r));
	r = pread(mem, small, 0, 0xf0000);
	check(r == 0, "read of 0 bytes returns 0", result(r));

	/* 6: bad user pointers */
	r = pread(mem, (void*)1, 16, 0xf0000);
	check(r < 0 && errno == B_BAD_ADDRESS,
		"read into an unmapped pointer: B_BAD_ADDRESS", result(r));
	r = pread(mem, (void*)0xffffffff80000000ULL, 16, 0xf0000);
	check(r < 0 && errno == B_BAD_ADDRESS,
		"read into a kernel pointer: B_BAD_ADDRESS", result(r));
	if (bar != 0) {
		r = pwrite(mem, (void*)1, 16, bar);
		check(r < 0 && errno == B_BAD_ADDRESS,
			"write from an unmapped pointer: B_BAD_ADDRESS", result(r));
	}

	/* physical addresses the CPU cannot address */
	uint32 bits = 36;
	cpuid_info cpuid;
	if (get_cpuid(&cpuid, 0x80000000, 0) == B_OK
		&& cpuid.eax_0.max_eax >= 0x80000008
		&& get_cpuid(&cpuid, 0x80000008, 0) == B_OK) {
		bits = cpuid.regs.eax & 0xff;
	}
	uint64 addressEnd = (uint64)1 << bits;
	snprintf(detail, sizeof(detail), "%u bits", bits);
	check(bits >= 32 && bits <= 63, "physical address width", detail);
	r = pread(mem, small, 16, addressEnd);
	check(r < 0 && errno == EINVAL,
		"read at the first address beyond the width fails with EINVAL",
		result(r));
	r = pread(mem, small, 32, addressEnd - 16);
	check(r < 0 && errno == EINVAL,
		"read reaching beyond the width fails with EINVAL", result(r));
	area_id badArea;
	void* badMapping = poke_map(poke, addressEnd, 4096, &badArea);
	check(badMapping == NULL,
		"poke refuses to map the first address beyond the width", NULL);
	badMapping = poke_map(poke, addressEnd - 4096, 8192, &badArea);
	check(badMapping == NULL,
		"poke refuses to map a range reaching beyond the width", NULL);
	badMapping = poke_map(poke, 0xf0000, 0, &badArea);
	check(badMapping == NULL, "poke refuses to map 0 bytes", NULL);

	if (bar != 0) {
		/* 7: device memory: ivshmem BAR 2, which the host checks */
		char hostPattern[64] = {};
		r = pread(mem, hostPattern, sizeof(hostPattern) - 1, bar);
		snprintf(detail, sizeof(detail), "%s, \"%s\"", result(r), hostPattern);
		check(r == sizeof(hostPattern) - 1
				&& strncmp(hostPattern, "HOST-", 5) == 0,
			"read the host's pattern from ivshmem BAR 2", detail);
		size_t length = strlen(pattern) + 1;
		r = pwrite(mem, pattern, length, bar + 8192 + 3);
		check(r == (ssize_t)length,
			"write a pattern to BAR 2 + 8195 (unaligned)", result(r));
		char back[256] = {};
		r = pread(mem, back, length, bar + 8192 + 3);
		check(r == (ssize_t)length && strcmp(back, pattern) == 0,
			"read the pattern back", back);

		/* 8: poke keeps working, and refuses kernel protection and addresses */
		mapped = poke_map(poke, bar, 4096 * 4, &area);
		check(mapped != NULL && strncmp((char*)mapped, "HOST-", 5) == 0,
			"poke maps BAR 2 and reads the host pattern", NULL);
		if (mapped != NULL) {
			mem_map_args args = {};
			args.signature = POKE_SIGNATURE;
			args.area = area;
			ioctl(poke, POKE_UNMAP_MEMORY, &args, sizeof(args));
		}
	}

	mem_map_args args = {};
	args.signature = POKE_SIGNATURE;
	args.name = "mem_test-bad";
	args.physical_address = 0xf0000;
	args.size = 4096;
	args.flags = B_ANY_KERNEL_ADDRESS;
	args.protection = B_READ_AREA;
	status_t s = ioctl(poke, POKE_MAP_MEMORY, &args, sizeof(args));
	snprintf(detail, sizeof(detail), "%s (%d)", strerror(s < 0 ? s : errno), s);
	check(s < 0, "poke refuses a kernel address specification", detail);
	args.flags = B_ANY_ADDRESS;
	args.protection = B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA;
	s = ioctl(poke, POKE_MAP_MEMORY, &args, sizeof(args));
	snprintf(detail, sizeof(detail), "%d", s);
	check(s < 0, "poke refuses kernel protection", detail);
	if (s >= 0)
		delete_area(args.area);
	args.address = (void*)0xffffffff80000000ULL;
	args.size = 4096;
	s = ioctl(poke, POKE_GET_PHYSICAL_ADDRESS, &args, sizeof(args));
	snprintf(detail, sizeof(detail), "%d, physical 0x%llx", s,
		(unsigned long long)args.physical_address);
	check(s < 0, "poke refuses the physical address of kernel memory", detail);

	printf("SUMMARY %d checks, %d failed\n", sChecks, sFailed);
	close(mem);
	close(poke);
	return sFailed != 0;
}

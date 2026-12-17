/*
 * Copyright 2007-2019, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Drivers.h>
#include <KernelExport.h>

#include <vm/vm_page.h>
#include <vm/vm_types.h>


#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>


#define DRIVER_NAME "mem"
#define DEVICE_NAME "misc/mem"

#define DEVMNT "/dev/"

/* size of the bounce buffer used between the target and the caller */
#define BOUNCE_SIZE 256

/* physical memory below this is always accessible: the BIOS data area,
   the EBDA, option ROMs, and the BIOS area with the ACPI RSDP and the
   SMBIOS entry point */
#define LOW_MEMORY_END 0x100000

/* also publish /dev/mem */
#define PUBLISH_DEV_MEM

static status_t mem_open(const char*, uint32, void**);
static status_t mem_close(void*);
static status_t mem_free(void*);
static status_t mem_read(void*, off_t, void*, size_t*);
static status_t mem_write(void*, off_t, const void*, size_t*);

static status_t mem_check_range(off_t position, size_t length);
static area_id mem_map_target(off_t position, size_t length, uint32 protection,
	void **virtualAddress);
static status_t mem_copy(uint8* target, uint8* buffer, size_t length,
	bool write);

static const char* mem_name[] = {
	DEVICE_NAME,
#ifdef PUBLISH_DEV_MEM
	DRIVER_NAME,
#endif
	NULL
};


device_hooks mem_hooks = {
	mem_open,
	mem_close,
	mem_free,
	NULL, /*mem_control,*/
	mem_read,
	mem_write,
};

int32 api_version = B_CUR_DRIVER_API_VERSION;


status_t
init_hardware(void)
{
	return B_OK;
}


status_t
init_driver(void)
{
	return B_OK;
}


void
uninit_driver(void)
{
}


const char**
publish_devices(void)
{
	return mem_name;
}


device_hooks*
find_device(const char* name)
{
	return &mem_hooks;
}


status_t
mem_open(const char* name, uint32 flags, void** cookie)
{
	// not really needed.
	*cookie = NULL;
	return B_OK;
}


status_t
mem_close(void* cookie)
{
	return B_OK;
}


status_t
mem_free(void* cookie)
{
	return B_OK;
}


status_t
mem_read(void* cookie, off_t position, void* buffer, size_t* numBytes)
{
	void *virtualAddress;
	area_id area;
	status_t status = B_OK;

	/* check permissions */
	if (getuid() != 0 && geteuid() != 0) {
		*numBytes = 0;
		return EPERM;
	}

	status = mem_check_range(position, *numBytes);
	if (status != B_OK || *numBytes == 0) {
		*numBytes = 0;
		return status;
	}

	area = mem_map_target(position, *numBytes, B_KERNEL_READ_AREA, &virtualAddress);
	if (area < 0) {
		*numBytes = 0;
		return area;
	}

	if (mem_copy((uint8*)virtualAddress, (uint8*)buffer, *numBytes, false) != B_OK) {
		*numBytes = 0;
		status = B_BAD_ADDRESS;
	}

	delete_area(area);
	return status;
}


status_t
mem_write(void* cookie, off_t position, const void* buffer, size_t* numBytes)
{
	void *virtualAddress;
	area_id area;
	status_t status = B_OK;

	/* check permissions */
	if (getuid() != 0 && geteuid() != 0) {
		*numBytes = 0;
		return EPERM;
	}

	status = mem_check_range(position, *numBytes);
	if (status != B_OK || *numBytes == 0) {
		*numBytes = 0;
		return status;
	}

	area = mem_map_target(position, *numBytes, B_KERNEL_WRITE_AREA, &virtualAddress);
	if (area < 0) {
		*numBytes = 0;
		return area;
	}

	if (mem_copy((uint8*)virtualAddress, (uint8*)buffer, *numBytes, true) != B_OK) {
		*numBytes = 0;
		status = B_BAD_ADDRESS;
	}

	delete_area(area);
	return status;
}


/*!	Returns the first physical address the CPU cannot address. Mapping
	anything at or above it would set reserved bits in the page tables.
*/
static uint64
mem_physical_address_end(void)
{
#if defined(__i386__) || defined(__x86_64__)
	cpuid_info info;
	uint32 bits = 36;
	if (get_cpuid(&info, 0x80000000, 0) == B_OK
		&& info.eax_0.max_eax >= 0x80000008
		&& get_cpuid(&info, 0x80000008, 0) == B_OK) {
		bits = info.regs.eax & 0xff;
	}
	if (bits < 32 || bits > 63)
		bits = 36;
	return (uint64)1 << bits;
#else
	return ~(uint64)0;
#endif
}


/*!	Checks that \a length bytes of physical memory at \a position may be
	accessed. Like a strict /dev/mem, the RAM the kernel manages is refused,
	other than in the first megabyte: reading or writing it would bypass
	every protection of the kernel and of the other teams. Firmware memory
	(the BIOS area, ACPI tables and other reserved ranges, which the kernel
	does not use) and device memory can be accessed. Addresses the CPU
	cannot address are refused.
*/
status_t
mem_check_range(off_t position, size_t length)
{
	phys_addr_t start, end;
	page_num_t page;

	if (position < 0)
		return EINVAL;
	if (length == 0)
		return B_OK;
	if (length > SSIZE_MAX - B_PAGE_SIZE
		|| (uint64)position >= mem_physical_address_end()
		|| length > mem_physical_address_end() - (uint64)position)
		return EINVAL;

	start = (phys_addr_t)position;
	end = start + length;
	if (end <= LOW_MEMORY_END)
		return B_OK;

	page = (start < LOW_MEMORY_END ? LOW_MEMORY_END : start) / B_PAGE_SIZE;
	for (; (phys_addr_t)page * B_PAGE_SIZE < end; page++) {
		// Pages outside the usable RAM, but within the range of it the
		// kernel keeps track of (firmware memory between RAM ranges, the
		// ACPI tables say), are unused.
		vm_page* ramPage = vm_lookup_page(page);
		if (ramPage != NULL && ramPage->State() != PAGE_STATE_UNUSED)
			return EPERM;
	}
	return B_OK;
}


/*!	Maps the physical memory to be accessed into the kernel. It is only
	ever accessed by the kernel, never by the caller directly, so this must
	be a kernel mapping: with user protection the pages would be user
	accessible, and with SMAP the kernel faults on them.
*/
area_id
mem_map_target(off_t position, size_t length, uint32 protection,
	void **virtualAddress)
{
	area_id area;
	phys_addr_t physicalAddress;
	size_t offset;
	size_t size;

	/* SIZE_MAX actually but 2G should be enough anyway */
	if (length > SSIZE_MAX - B_PAGE_SIZE)
		return EINVAL;

	/* the first page address */
	physicalAddress = (phys_addr_t)position & ~((off_t)B_PAGE_SIZE - 1);

	/* offset of target into it */
	offset = position - (off_t)physicalAddress;

	/* size of the whole mapping (page rounded) */
	size = (offset + length + B_PAGE_SIZE - 1) & ~((size_t)B_PAGE_SIZE - 1);
	area = map_physical_memory("mem_driver_temp", physicalAddress, size,
		B_ANY_KERNEL_ADDRESS, protection, virtualAddress);
	if (area < 0)
		return area;

	*virtualAddress = (void*)((addr_t)(*virtualAddress) + offset);
	return area;
}


/*!	Copies with naturally aligned 8 byte accesses where \a to and \a from
	allow it, and with single byte accesses otherwise.
*/
static void
mem_copy_aligned(volatile uint8* to, volatile const uint8* from, size_t length)
{
	while (length > 0) {
		if ((((addr_t)to | (addr_t)from) % sizeof(uint64)) == 0
			&& length >= sizeof(uint64)) {
			*(volatile uint64*)to = *(volatile const uint64*)from;
			to += sizeof(uint64);
			from += sizeof(uint64);
			length -= sizeof(uint64);
		} else {
			*to++ = *from++;
			length--;
		}
	}
}


/*!	Copies \a length bytes between the mapped \a target and the caller's
	\a buffer. The target is mapped with the default memory type, which is
	Device memory on arm64. Unaligned accesses fault there, and user_memcpy()
	may make them, so the target is only accessed through mem_copy_aligned()
	and a bounce buffer with the same alignment.
*/
status_t
mem_copy(uint8* target, uint8* buffer, size_t length, bool write)
{
	uint64 bounceBuffer[BOUNCE_SIZE / sizeof(uint64) + 1];

	/* give the bounce buffer the target's alignment */
	uint8* bounce = (uint8*)bounceBuffer + (addr_t)target % sizeof(uint64);

	while (length > 0) {
		size_t chunk = min_c(length, BOUNCE_SIZE);

		if (write) {
			if (user_memcpy(bounce, buffer, chunk) != B_OK)
				return B_BAD_ADDRESS;
			mem_copy_aligned(target, bounce, chunk);
		} else {
			mem_copy_aligned(bounce, target, chunk);
			if (user_memcpy(buffer, bounce, chunk) != B_OK)
				return B_BAD_ADDRESS;
		}

		target += chunk;
		buffer += chunk;
		length -= chunk;
	}

	return B_OK;
}

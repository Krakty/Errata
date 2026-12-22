/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <kernel_stack_depth.h>

#include <string.h>

#include <KernelExport.h>

#include <arch/debug.h>
#include <debug.h>
#include <elf.h>
#include <interrupts.h>
#include <kernel.h>
#include <smp.h>
#include <util/AutoLock.h>


/*!	Only chains deeper than this are reported. A thread that blocks or faults
	this deep has used half of its stack.
*/
static const size_t kReportThreshold = KERNEL_STACK_SIZE / 2;
static const int32 kMaxFrames = 96;


struct stack_depth_record {
	thread_id	thread;
	char		name[B_OS_NAME_LENGTH];
	size_t		used;
	size_t		size;
	int32		count;
	addr_t		returnAddresses[kMaxFrames];
};


size_t gKernelStackDepthMax = kReportThreshold;

static spinlock sRecordLock = B_SPINLOCK_INITIALIZER;
static stack_depth_record sRecord;
	// the deepest chain seen, protected by sRecordLock
static int32 sRecordChangeCount;
static int32 sReportedChangeCount;
static stack_depth_record sReportRecord;
	// copy used by the kernel daemon
static size_t sDeletedThreadMax = kReportThreshold;
	// the deepest use found in the stack of a deleted thread, protected by
	// sRecordLock


/*!	Saves the current thread's call chain. Uses no stack of its own beyond
	arch_get_stack_trace(): the record is static, and a CPU that finds it busy
	just skips this sample.
*/
void
kernel_stack_depth_record(Thread* thread, size_t used)
{
	cpu_status state = disable_interrupts();
	if (!try_acquire_spinlock(&sRecordLock)) {
		restore_interrupts(state);
		return;
	}

	if (used > gKernelStackDepthMax) {
		gKernelStackDepthMax = used;

		sRecord.thread = thread->id;
		strlcpy(sRecord.name, thread->name, sizeof(sRecord.name));
		sRecord.used = used;
		sRecord.size = thread->kernel_stack_top - thread->kernel_stack_base
			- KERNEL_STACK_GUARD_PAGES * B_PAGE_SIZE;
		sRecord.count = arch_get_stack_trace(sRecord.returnAddresses,
			kMaxFrames, 0, 0, STACK_TRACE_KERNEL);
		sRecordChangeCount++;
	}

	release_spinlock(&sRecordLock);
	restore_interrupts(state);
}


/*!	Called when \a thread is deleted. With KDEBUG init_thread_kernel_stack()
	has filled the stack with 0xcc; what the thread has overwritten of that,
	in interrupt handlers as well, is the most it ever used. (Up to the
	deepest word that is not 0xcccccccc: a few bytes less are reported, if the
	thread happened to store just that value at its deepest point.)
*/
void
kernel_stack_depth_thread_deleted(Thread* thread)
{
#if KDEBUG > 0 && defined(STACK_GROWS_DOWNWARDS)
	const uint32* bottom = (const uint32*)(thread->kernel_stack_base
		+ KERNEL_STACK_GUARD_PAGES * B_PAGE_SIZE);
	const uint32* top = (const uint32*)thread->kernel_stack_top;
	const uint32* unused = bottom;
	while (unused < top && *unused == 0xcccccccc)
		unused++;
	if (unused == bottom) {
		// never filled (an idle thread, for instance)
		return;
	}

	size_t used = (addr_t)top - (addr_t)unused;
	if (used <= sDeletedThreadMax)
		return;

	InterruptsSpinLocker locker(sRecordLock);
	if (used <= sDeletedThreadMax)
		return;
	sDeletedThreadMax = used;
	locker.Unlock();

	dprintf("kernel stack: thread %" B_PRId32 " \"%s\" has used %" B_PRIuSIZE
		" of %" B_PRIuSIZE " bytes\n", thread->id, thread->name, used,
		(size_t)((addr_t)top - (addr_t)bottom));
#endif
}


static bool
copy_record(stack_depth_record& record)
{
	InterruptsSpinLocker locker(sRecordLock);
	if (sRecordChangeCount == sReportedChangeCount)
		return false;

	sReportedChangeCount = sRecordChangeCount;
	memcpy(&record, &sRecord, sizeof(record));
	return true;
}


static void
print_record(const stack_depth_record& record, bool debugger)
{
	void (*print)(const char*, ...) = debugger ? kprintf : dprintf;

	print("kernel stack: deepest use %" B_PRIuSIZE " of %" B_PRIuSIZE
		" bytes, thread %" B_PRId32 " \"%s\":\n", record.used, record.size,
		record.thread, record.name);

	for (int32 i = 0; i < record.count; i++) {
		addr_t address = record.returnAddresses[i];
		addr_t baseAddress = 0;
		const char* symbol = NULL;
		const char* image = NULL;
		if (debugger) {
			elf_debug_lookup_symbol_address(address, &baseAddress, &symbol,
				&image, NULL);
		} else {
			// Outside of the kernel debugger the images have to be locked
			// and the names copied. Only the kernel daemon gets here, hence
			// the static buffers.
			static char sSymbolName[256];
			static char sImageName[B_FILE_NAME_LENGTH];
			if (elf_lookup_symbol_address(address, &baseAddress, sSymbolName,
					sizeof(sSymbolName), sImageName, sizeof(sImageName),
					NULL) == B_OK) {
				if (sSymbolName[0] != '\0')
					symbol = sSymbolName;
				if (sImageName[0] != '\0')
					image = sImageName;
			}
		}

		if (symbol != NULL) {
			print("  %2" B_PRId32 " %#" B_PRIxADDR " <%s> %s + %#" B_PRIxADDR
				"\n", i, address, image != NULL ? image : "?", symbol,
				address - baseAddress);
		} else {
			print("  %2" B_PRId32 " %#" B_PRIxADDR " <%s>\n", i, address,
				image != NULL ? image : "?");
		}
	}
}


static void
report_daemon(void*, int)
{
	if (!copy_record(sReportRecord))
		return;

	print_record(sReportRecord, false);
}


static int
dump_stack_depth(int argc, char** argv)
{
	if (argc > 2 || (argc == 2 && strcmp(argv[1], "reset") != 0)) {
		print_debugger_command_usage(argv[0]);
		return 0;
	}

	if (argc == 2) {
		// Without sRecordLock: the other CPUs are halted in the kernel
		// debugger, possibly one of them with the lock held, in
		// kernel_stack_depth_record(). That one completes its record when
		// the system continues, which is as good as a record made after the
		// reset.
		gKernelStackDepthMax = kReportThreshold;
		sRecord.count = 0;
		sRecord.used = 0;
		sDeletedThreadMax = kReportThreshold;
		kprintf("kernel stack depth record reset\n");
		return 0;
	}

	if (sDeletedThreadMax > kReportThreshold) {
		kprintf("deepest kernel stack use of a deleted thread: %" B_PRIuSIZE
			" bytes\n", sDeletedThreadMax);
	}

	if (sRecord.used == 0) {
		kprintf("no kernel stack deeper than %" B_PRIuSIZE " bytes seen\n",
			kReportThreshold);
		return 0;
	}

	print_record(sRecord, true);
	return 0;
}


void
kernel_stack_depth_init(void)
{
	register_kernel_daemon(&report_daemon, NULL, 10);
		// once a second

	add_debugger_command_etc("stack_depth", &dump_stack_depth,
		"Show the deepest kernel stack use seen",
		"[ reset ]\n"
		"Prints the deepest kernel stack use seen when a thread blocked or\n"
		"faulted, with its call chain, and the deepest use found in the\n"
		"stack of a deleted thread (KDEBUG only). Only uses of more than\n"
		"half the stack are recorded.\n"
		"  reset  -  Forgets the record.\n", 0);
}

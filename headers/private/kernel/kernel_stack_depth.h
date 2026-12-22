/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_KERNEL_STACK_DEPTH_H
#define _KERNEL_KERNEL_STACK_DEPTH_H


#include <thread_types.h>


/*!	Kernel stack high-water mark. kernel_stack_depth_check() is called where
	threads go deep and block or fault (the scheduler, the page fault handler).
	When a thread's kernel stack use passes the deepest seen so far (and the
	reporting threshold), the call chain is saved and written to the syslog,
	and the "stack_depth" debugger command shows it. Overflows of the stack
	(16 kB on x86_64) end in a double fault without a usable trace, so this
	finds the deep chains before they get there.

	Interrupt handlers run on top of such a chain, and they go deeper than
	the point where the interrupted thread is rescheduled. On kernels with
	KDEBUG, where the stack of a new thread is filled with 0xcc,
	kernel_stack_depth_thread_deleted() looks how much of the fill is left
	when the thread is deleted, and the deepest use any thread has made of its
	stack is written to the syslog, too.
*/


extern size_t gKernelStackDepthMax;


#ifdef __cplusplus
extern "C" {
#endif

void kernel_stack_depth_init(void);
void kernel_stack_depth_record(Thread* thread, size_t used);
void kernel_stack_depth_thread_deleted(Thread* thread);

#ifdef __cplusplus
}
#endif


static inline void
kernel_stack_depth_check(Thread* thread)
{
	addr_t sp = (addr_t)__builtin_frame_address(0);
	if (thread == NULL || sp < thread->kernel_stack_base
		|| sp >= thread->kernel_stack_top) {
		return;
	}

	size_t used = thread->kernel_stack_top - sp;
	if (used > gKernelStackDepthMax)
		kernel_stack_depth_record(thread, used);
}


#endif	// _KERNEL_KERNEL_STACK_DEPTH_H

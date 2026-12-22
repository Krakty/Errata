/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Lets threads use the CPU and sleep while they are pinned to a CPU, which
	only kernel code can do: such threads wait in the run queue of their CPU
	instead of the one of its core. For scheduler_starvation_test.
*/


#include "scheduler_pin_test.h"

#include <stdlib.h>
#include <string.h>

#include <KernelExport.h>

#include <kernel.h>
#include <smp.h>
#include <thread.h>


static const bigtime_t kMaxDuration = 60 * 1000000LL;

static int64 sLoopsPerMillisecond;

int32 api_version = B_CUR_DRIVER_API_VERSION;


static void
loops(int64 count)
{
	volatile uint64 x = 1;
	for (int64 i = 0; i < count; i++)
		x = x * 6364136223846793005ULL + 1;
}


static void
calibrate()
{
	int64 count = 0;
	bigtime_t end = system_time() + 50000;
	while (system_time() < end) {
		loops(10000);
		count += 10000;
	}
	sLoopsPerMillisecond = count / 50;
}


static status_t
pin_test_open(const char* name, uint32 flags, void** _cookie)
{
	int64* progress = (int64*)malloc(sizeof(int64));
	if (progress == NULL)
		return B_NO_MEMORY;
	*progress = 0;
	*_cookie = progress;
	return B_OK;
}


static status_t
pin_test_close(void* cookie)
{
	return B_OK;
}


static status_t
pin_test_free(void* cookie)
{
	free(cookie);
	return B_OK;
}


static status_t
pin_test_run(int64* progress, const scheduler_pin_test_run& run)
{
	if (run.work <= 0 || run.sleep < 0 || run.duration <= 0
		|| run.duration > kMaxDuration) {
		return B_BAD_VALUE;
	}

	Thread* thread = thread_get_current_thread();
	thread_pin_to_current_cpu(thread);
	if (smp_get_current_cpu() != run.cpu) {
		thread_unpin_from_current_cpu(thread);
		return B_BUSY;
	}

	const int64 count = sLoopsPerMillisecond * run.work / 1000;
	const bigtime_t end = system_time() + run.duration;
	while (system_time() < end) {
		loops(count);
		atomic_add64(progress, 1);
		if (run.sleep > 0)
			snooze(run.sleep);
	}

	thread_unpin_from_current_cpu(thread);
	return B_OK;
}


static status_t
pin_test_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	int64* progress = (int64*)cookie;

	switch (op) {
		case SCHEDULER_PIN_TEST_RUN:
		{
			scheduler_pin_test_run run;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&run, buffer, sizeof(run)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return pin_test_run(progress, run);
		}

		case SCHEDULER_PIN_TEST_GET_PROGRESS:
		{
			int64 value = atomic_get64(progress);
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(buffer, &value, sizeof(value)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
pin_test_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_OK;
}


static status_t
pin_test_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	return B_NOT_ALLOWED;
}


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	calibrate();
	return B_OK;
}


void
uninit_driver()
{
}


const char**
publish_devices()
{
	static const char* devices[] = { SCHEDULER_PIN_TEST_DEVICE, NULL };
	return devices;
}


device_hooks*
find_device(const char* name)
{
	static device_hooks hooks = {
		pin_test_open,
		pin_test_close,
		pin_test_free,
		pin_test_control,
		pin_test_read,
		pin_test_write,
		NULL,
		NULL,
		NULL,
		NULL
	};

	return &hooks;
}

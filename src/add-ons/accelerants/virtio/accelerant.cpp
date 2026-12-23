/*
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Copyright 2016, Jessica Hamilton, jessica.l.hamilton@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include "accelerant_protos.h"
#include "accelerant.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <syslog.h>

#include <AutoDeleterOS.h>


#define TRACE_ACCELERANT
#ifdef TRACE_ACCELERANT
extern "C" void _sPrintf(const char *format, ...);
#	define TRACE(x) _sPrintf x
#else
#	define TRACE(x) ;
#endif


struct accelerant_info *gInfo;


//	#pragma mark -


/*!	This is the common accelerant_info initializer. It is called by
	both, the first accelerant and all clones.
*/
static status_t
init_common(int device, bool isClone)
{
	// initialize global accelerant info structure

	gInfo = (accelerant_info *)malloc(sizeof(accelerant_info));
	MemoryDeleter infoDeleter(gInfo);
	if (gInfo == NULL)
		return B_NO_MEMORY;

	memset(gInfo, 0, sizeof(accelerant_info));

	gInfo->is_clone = isClone;
	gInfo->device = device;
	gInfo->current_mode = UINT16_MAX;

	// get basic info from driver

	area_id sharedArea;
	if (ioctl(device, VIRTIO_GPU_GET_PRIVATE_DATA, &sharedArea, sizeof(area_id)) != 0)
		return B_ERROR;

	AreaDeleter sharedDeleter(clone_area("virtio_gpu shared info",
		(void **)&gInfo->shared_info, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, sharedArea));
	status_t status = gInfo->shared_info_area = sharedDeleter.Get();
	if (status < B_OK)
		return status;

	infoDeleter.Detach();
	sharedDeleter.Detach();
	return B_OK;
}


/*!	Cleans up everything done by a successful init_common(). */
static void
uninit_common(void)
{
	delete_area(gInfo->shared_info_area);
	gInfo->shared_info_area = -1;
	gInfo->shared_info = NULL;

	// close the file handle ONLY if we're the clone
	// (this is what Be tells us ;)
	if (gInfo->is_clone)
		close(gInfo->device);

	free(gInfo);
}


//	#pragma mark - public accelerant functions


/*!	Init primary accelerant */
status_t
virtio_gpu_init_accelerant(int device)
{
	TRACE(("virtio_gpu_init_accelerant()\n"));

	status_t status = init_common(device, false);
	if (status != B_OK)
		return status;

	status = create_mode_list();
	if (status != B_OK) {
		uninit_common();
		return status;
	}

	// a previous app_server may have died while reporting
	virtio_gpu_set_damage_reporting(false);
	return B_OK;
}


ssize_t
virtio_gpu_accelerant_clone_info_size(void)
{
	// clone info is device name, so return its maximum size
	return B_PATH_NAME_LENGTH;
}


void
virtio_gpu_get_accelerant_clone_info(void *info)
{
	ioctl(gInfo->device, VIRTIO_GPU_GET_DEVICE_NAME, info, B_PATH_NAME_LENGTH);
}


status_t
virtio_gpu_clone_accelerant(void *info)
{
	TRACE(("virtio_gpu_clone_accelerant()\n"));

	// create full device name
	char path[MAXPATHLEN];
	strcpy(path, "/dev/");
	strcat(path, (const char *)info);

	// a clone lives in an ordinary application: keep its children from
	// inheriting the device
	int fd = open(path, B_READ_WRITE | O_CLOEXEC);
	if (fd < 0)
		return errno;

	status_t status = init_common(fd, true);
	if (status != B_OK)
		goto err1;

	// get read-only clone of supported display modes
	status = gInfo->mode_list_area = clone_area(
		"virtio_gpu cloned modes", (void **)&gInfo->mode_list,
		B_ANY_ADDRESS, B_READ_AREA, gInfo->shared_info->mode_list_area);
	if (status < B_OK)
		goto err2;

	return B_OK;

err2:
	// closes fd as well, since this is a clone
	uninit_common();
	return status;
err1:
	close(fd);
	return status;
}


/*!	This function is called for both, the primary accelerant and all of
	its clones.
*/
void
virtio_gpu_uninit_accelerant(void)
{
	TRACE(("virtio_gpu_uninit_accelerant()\n"));

	// whoever comes next must report changes before they are relied on
	virtio_gpu_set_damage_reporting(false);

	// delete accelerant instance data
	delete_area(gInfo->mode_list_area);
	gInfo->mode_list = NULL;

	uninit_common();
}


status_t
virtio_gpu_get_accelerant_device_info(accelerant_device_info *info)
{
	info->version = B_ACCELERANT_VERSION;
	strcpy(info->name, "VirtioGpu Driver");
	strcpy(info->chipset, "Virtio");
		// ToDo: provide some more insight here...
	strcpy(info->serial_no, "None");

#if 0
	info->memory = ???
	info->dac_speed = ???
#endif

	return B_OK;
}


/*!	Released by the driver when the display shows the last update, or when
	none is due, like a vertical blank.
*/
sem_id
virtio_gpu_accelerant_retrace_semaphore()
{
	return gInfo->shared_info->retrace_sem;
}


/*!	Passes the rectangles to the driver, which copies them from the page to
	the display. More than fit into one call are merged into their bounds.
*/
/*!	Writes an update of the page shown to the damage ring in the shared
	info: see virtio_gpu_shared_info. Returns false if it doesn't fit, or is
	for another page; it is then given with an ioctl.
*/
static bool
give_damage(uint32 page, const display_update_rect* rects, uint32 count)
{
	virtio_gpu_shared_info* shared = gInfo->shared_info;
	if (!gInfo->explicit_updates || count == 0
		|| count > VIRTIO_GPU_DAMAGE_SLOTS / 4
		|| (int32)page != atomic_get(&shared->shown_page)) {
		return false;
	}

	const uint32 mask = VIRTIO_GPU_DAMAGE_SLOTS - 1;
	uint32 head;
	while (true) {
		head = (uint32)atomic_get(&shared->damage_head);
		bool free = true;
		for (uint32 i = 0; i < count; i++) {
			const int32 sequence
				= atomic_get(&shared->damage[(head + i) & mask].sequence);
			if (sequence != (int32)(head + i)) {
				free = false;
				if ((int32)(sequence - (int32)(head + i)) < 0)
					return false;
						// the driver hasn't taken it yet: the ring is full
				break;
			}
		}
		if (!free)
			continue;
			// another thread took it meanwhile
		if ((uint32)atomic_test_and_set(&shared->damage_head,
				(int32)(head + count), (int32)head) == head) {
			break;
		}
	}

	const bigtime_t now = system_time();
	for (uint32 i = 0; i < count; i++) {
		virtio_gpu_damage_slot& slot = shared->damage[(head + i) & mask];
		slot.page = page;
		slot.last = i == count - 1;
		slot.time = now;
		slot.rect = rects[i];
		// a full barrier: the driver may only see it written, and this has
		// to see damage_idle after it does
		atomic_get_and_set(&slot.sequence, (int32)(head + i + 1));
	}
	if (atomic_get(&shared->damage_idle) != 0)
		ioctl(gInfo->device, VIRTIO_GPU_DAMAGE_GIVEN, NULL, 0);
	return true;
}


status_t
virtio_gpu_accelerant_update_display(uint32 page, const display_update_rect* rects,
	uint32 count)
{
	if (give_damage(page, rects, count))
		return B_OK;

	virtio_gpu_update_display update;
	update.page = page;
	if (count <= VIRTIO_GPU_MAX_UPDATE_RECTS) {
		update.count = count;
		memcpy(update.rects, rects, count * sizeof(display_update_rect));
	} else {
		display_update_rect& bounds = update.rects[0];
		bounds = rects[0];
		for (uint32 i = 1; i < count; i++) {
			bounds.left = min_c(bounds.left, rects[i].left);
			bounds.top = min_c(bounds.top, rects[i].top);
			bounds.right = max_c(bounds.right, rects[i].right);
			bounds.bottom = max_c(bounds.bottom, rects[i].bottom);
		}
		update.count = 1;
	}

	size_t size = offsetof(virtio_gpu_update_display, rects)
		+ update.count * sizeof(display_update_rect);
	if (ioctl(gInfo->device, VIRTIO_GPU_UPDATE_DISPLAY, &update, size) != 0)
		return errno;
	return B_OK;
}


static status_t
draw_on_page(uint32 page, uint32 drawing)
{
	virtio_gpu_draw_on_page draw = { page, drawing };
	if (ioctl(gInfo->device, VIRTIO_GPU_DRAW_ON_PAGE, &draw, sizeof(draw))
			!= 0) {
		return errno;
	}
	return B_OK;
}


//! How long drawing waits for a copy before it sleeps in the driver.
static const bigtime_t kCopySpinTime = 200;


static inline void
cpu_relax()
{
#if defined(__i386__) || defined(__x86_64__)
	__asm__ __volatile__("pause");
#endif
}


/*!	Drawing is counted in the info shared with the driver, which app_server
	does for every change it shows: the driver is only called when its
	update thread waits for drawing to end, or drawing has to wait for it.
	The driver sets copy_exclusive before it looks at page_drawers, and
	drawing counts itself before it looks at copy_exclusive, each with a
	full barrier: one of the two sees the other.
*/
status_t
virtio_gpu_accelerant_draw_on_display_page(uint32 page, bool drawing)
{
	virtio_gpu_shared_info* shared = gInfo->shared_info;
	if (!gInfo->explicit_updates) {
		return draw_on_page(page, drawing
			? VIRTIO_GPU_DRAWING_BEGINS : VIRTIO_GPU_DRAWING_ENDS);
	}

	if (drawing) {
		bigtime_t spinUntil = 0;
		while (true) {
			atomic_add(&shared->page_drawers, 1);
			if (atomic_get(&shared->copy_exclusive) == 0) {
				atomic_add(&shared->draw_starts, 1);
				return B_OK;
			}
			// The driver copies the page alone.
			if (atomic_add(&shared->page_drawers, -1) == 1
				&& atomic_get(&shared->drawers_awaited) != 0) {
				draw_on_page(page, VIRTIO_GPU_DRAWING_ENDED);
			}

			// The copy is over in a moment, mostly: waiting for it here
			// spares sleeping in the driver, and being woken, which takes
			// longer than the copy. It's waited for in the driver once it
			// takes longer than that.
			if (spinUntil == 0)
				spinUntil = system_time() + kCopySpinTime;
			while (atomic_get(&shared->copy_exclusive) != 0
				&& system_time() < spinUntil) {
				cpu_relax();
			}
			if (atomic_get(&shared->copy_exclusive) != 0)
				return draw_on_page(page, VIRTIO_GPU_DRAWING_BEGINS);
		}
	}

	if (atomic_add(&shared->page_drawers, -1) == 1
		&& atomic_get(&shared->drawers_awaited) != 0) {
		return draw_on_page(page, VIRTIO_GPU_DRAWING_ENDED);
	}
	return B_OK;
}


status_t
virtio_gpu_accelerant_set_display_updates(uint32 mode)
{
	if (ioctl(gInfo->device, VIRTIO_GPU_SET_DISPLAY_UPDATES, &mode,
			sizeof(mode)) != 0) {
		return errno;
	}
	gInfo->explicit_updates = mode == B_DISPLAY_UPDATES_EXPLICIT;
	return B_OK;
}


/*!	The driver copies the whole frame buffer to the host when anything
	changed, so only the fact that something did matters here.
*/
void
virtio_gpu_flush_region(const fill_rect_params* rects, uint32 count)
{
	(void)rects;
	if (count > 0)
		atomic_add(&gInfo->shared_info->damage_sequence, 1);
}


void
virtio_gpu_set_damage_reporting(bool complete)
{
	atomic_set(&gInfo->shared_info->damage_reporting, complete ? 1 : 0);
}


status_t
virtio_gpu_get_present_feedback(accelerant_present_feedback *feedback)
{
	if (feedback == NULL || feedback->size < sizeof(accelerant_present_feedback))
		return B_BAD_VALUE;

	virtio_gpu_shared_info *shared = gInfo->shared_info;
	for (int attempt = 0; attempt < 16; attempt++) {
		int32 gen1 = atomic_get(&shared->present_gen);
		if ((gen1 & 1) != 0)
			continue;

		uint64 seq = shared->present_sequence;
		bigtime_t flipTime = shared->present_time;
		bigtime_t interval = shared->refresh_interval;

		int32 gen2 = atomic_get(&shared->present_gen);
		if (gen1 == gen2) {
			feedback->sequence = seq;
			feedback->flip_time = flipTime;
			feedback->refresh_interval = interval;
			return B_OK;
		}
	}

	return B_BUSY;
}


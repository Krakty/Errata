/*
 * Copyright 2005-2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_INFO_H
#define VIRTIO_INFO_H


#include <Drivers.h>
#include <Accelerant.h>

#include <edid.h>


struct virtio_gpu_shared_info {
	area_id			mode_list_area;		// area containing display mode list
	uint32			mode_count;
	display_mode	current_mode;
	uint32			bytes_per_row;

	area_id			frame_buffer_area;	// area of frame buffer
	uint8*			frame_buffer;
		// pointer to frame buffer (visible by all apps!)

	edid1_raw		edid_raw;
	bool			has_edid;
	uint32			dpms_capabilities;

	char			name[32];
	uint32			vram_size;

	uint32			max_width;			// the framebuffer's size, which
	uint32			max_height;			// limits the display modes
	size_t			frame_buffer_size;	// in bytes: room for the pages

	sem_id			retrace_sem;		// released when an update is shown
};

//----------------- ioctl() interface ----------------

// list ioctls
enum {
	VIRTIO_GPU_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
	VIRTIO_GPU_GET_DEVICE_NAME,
	VIRTIO_GPU_SET_DISPLAY_MODE,
	VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY,
	VIRTIO_GPU_UPDATE_DISPLAY,			// virtio_gpu_update_display
	VIRTIO_GPU_SET_DISPLAY_UPDATES,		// uint32, B_DISPLAY_UPDATES_*
	VIRTIO_GPU_DRAW_ON_PAGE,			// virtio_gpu_draw_on_page
	VIRTIO_GPU_GET_LAYOUT,				// display_mode
};


// the most rectangles one update passes; more are merged by the accelerant
#define VIRTIO_GPU_MAX_UPDATE_RECTS	64

struct virtio_gpu_update_display {
	uint32				page;
	uint32				count;
	display_update_rect	rects[VIRTIO_GPU_MAX_UPDATE_RECTS];
};


struct virtio_gpu_draw_on_page {
	uint32				page;
	uint32				drawing;
};

// VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY: waits until the host changed the size it
// wants for scanout 0 (a viewer window was resized, for example) after the
// change \c count names, or until \c timeout passed, and returns that size.
// Count 0 returns at once.
struct virtio_gpu_host_display {
	uint32			count;		// in: last change seen, out: current change
	uint32			width;		// out
	uint32			height;		// out
	uint32			enabled;	// out
	bigtime_t		timeout;	// in, relative
};


#endif	/* VIRTIO_INFO_H */

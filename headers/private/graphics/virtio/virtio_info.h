/*
 * Copyright 2005-2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_INFO_H
#define VIRTIO_INFO_H


#include <Drivers.h>
#include <Accelerant.h>

#include <edid.h>


// The longest edge of a display mode. Within it a mode fits when it has no
// more pixels than a framebuffer page (max_width by max_height).
#define VIRTIO_GPU_MAX_MODE_EDGE	8192

// The pixels of a framebuffer page, which the driver gives in max_width and
// max_height. A program without the shared info goes by these.
#define VIRTIO_GPU_PAGE_WIDTH		3840
#define VIRTIO_GPU_PAGE_HEIGHT		2160


/*!	Whether a desktop of \a width by \a height fits a framebuffer page of
	\a pageWidth by \a pageHeight: one of another shape with no more pixels
	fits as well, three outputs side by side, or one that is very wide.
*/
static inline bool
virtio_gpu_size_fits(uint32 width, uint32 height, uint32 pageWidth,
	uint32 pageHeight)
{
	return width <= VIRTIO_GPU_MAX_MODE_EDGE
		&& height <= VIRTIO_GPU_MAX_MODE_EDGE
		&& (uint64)width * height <= (uint64)pageWidth * pageHeight;
}


/*!	Makes a size that does not fit smaller by an eighth at a time, which
	about keeps its shape, until it fits. A size that fits is left alone.
*/
static inline void
virtio_gpu_shrink_to_fit(uint32& width, uint32& height, uint32 pageWidth,
	uint32 pageHeight)
{
	while (!virtio_gpu_size_fits(width, height, pageWidth, pageHeight)) {
		width = (uint32)((uint64)width * 7 / 8) & ~7;
		height = (uint32)((uint64)height * 7 / 8);
	}
}


// What the client with explicit updates has drawn, in a ring it shares with
// the driver: see virtio_gpu_shared_info::damage.
#define VIRTIO_GPU_DAMAGE_SLOTS		128		// a power of two

struct virtio_gpu_damage_slot {
	int32				sequence;	// the position the slot is free for, or
									// that plus one once it is written
	uint16				page;
	uint16				last;		// the update's last rectangle
	bigtime_t			time;		// when the update was given
	display_update_rect	rect;
};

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

	uint32			max_width;			// the size of a framebuffer page: a
	uint32			max_height;			// mode has at most as many pixels
	size_t			frame_buffer_size;	// in bytes: room for the pages

	sem_id			retrace_sem;		// released when an update is shown

	// Drawing on the page shown, as the client with explicit updates
	// counts it without calling the driver; see VIRTIO_GPU_DRAW_ON_PAGE.
	int32			page_drawers;		// drawing on it now
	int32			draw_starts;		// times drawing on it began
	int32			copy_exclusive;		// set while the driver copies it:
										// drawing waits in the driver
	int32			drawers_awaited;	// the driver waits for page_drawers
										// to come to 0

	// Updates of the page shown, given without calling the driver. A client
	// takes the slots for all of an update's rectangles at once by moving
	// damage_head on from a position whose slots' sequence equals their
	// position, writes them, and sets each sequence to its position plus
	// one. The driver takes whole updates from there and sets the sequence
	// to the position a lap later. While damage_idle is set the client
	// wakes the driver with VIRTIO_GPU_DAMAGE_GIVEN. An update for another
	// page, or one that doesn't fit, goes with VIRTIO_GPU_UPDATE_DISPLAY.
	int32			shown_page;			// the page updates are for
	int32			damage_idle;		// the driver waits for an update
	int32			damage_head;		// the next position to take
	virtio_gpu_damage_slot	damage[VIRTIO_GPU_DAMAGE_SLOTS];

	int32			damage_reporting;	// set by the accelerant, see
	int32			damage_sequence;	// accelerant_set_damage_reporting
	int32			present_gen;		// seqlock (odd while updating)
	uint64			present_sequence;
	bigtime_t		present_time;
	bigtime_t		refresh_interval;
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
	VIRTIO_GPU_DAMAGE_GIVEN,			// none: there are updates in the
										// shared info
};


// the most rectangles one update passes; more are merged by the accelerant
#define VIRTIO_GPU_MAX_UPDATE_RECTS	64

struct virtio_gpu_update_display {
	uint32				page;
	uint32				count;
	display_update_rect	rects[VIRTIO_GPU_MAX_UPDATE_RECTS];
};


// VIRTIO_GPU_DRAW_ON_PAGE: the client counts drawing on the page shown in
// the shared info itself. It calls the driver to begin drawing only while
// copy_exclusive is set, and when it ends drawing while drawers_awaited is.
enum {
	VIRTIO_GPU_DRAWING_ENDS = 0,		// counts it down and wakes the driver
	VIRTIO_GPU_DRAWING_BEGINS = 1,		// waits for the copy and counts it
	VIRTIO_GPU_DRAWING_ENDED = 2,		// counted down already: wakes the
										// driver only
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

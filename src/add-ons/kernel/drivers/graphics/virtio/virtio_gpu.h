/*
 * Copyright 2023, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H


#include <condition_variable.h>
#include <graphic_driver.h>
#include <lock.h>
#include <virtio.h>
#include <virtio_info.h>

#include "viogpu.h"


#define VIRTIO_GPU_DEVICE_MODULE_NAME "drivers/graphics/virtio_gpu/device_v1"
#define VIRTIO_GPU_RENDER_MODULE_NAME "drivers/graphics/virtio_gpu/render_v1"

// Commands are in flight concurrently: each one has a request with a slot
// for the command and its response, and trailing data (SUBMIT_3D streams,
// backing entries, large responses) in pages of the staging pool.
#define VIRTIO_GPU_REQUEST_COUNT		128
#define VIRTIO_GPU_SLOT_SIZE			4096
#define VIRTIO_GPU_STAGING_POOL_SIZE	(8 * 1024 * 1024)
#define VIRTIO_GPU_STAGING_PAGES		(VIRTIO_GPU_STAGING_POOL_SIZE / B_PAGE_SIZE)
// the most trailing data a single command may have
#define VIRTIO_GPU_STAGING_SIZE			(1024 * 1024)
#define VIRTIO_GPU_MAX_CAPSETS			8

// How long a caller waits for the host to answer a command before it gives
// up with B_TIMED_OUT. The request stays with the device until the host
// answers it or the device is reset.
#define VIRTIO_GPU_COMMAND_TIMEOUT		10000000

#define VIRTIO_GPU_REQUEST_PENDING		0
#define VIRTIO_GPU_REQUEST_DONE			1
#define VIRTIO_GPU_REQUEST_ABANDONED	2

// render node resources; the display's IDs count up from 1
#define VIRTIO_GPU_FIRST_RENDER_RESOURCE	0x10000

#define VIRTIO_GPU_FLAG_INFO_RING_IDX	(1 << 1)


typedef struct {
	uint32	id;
	uint32	maxVersion;
	uint32	maxSize;
} virtio_gpu_capset;


/*!	A fence timeline: a context's ring, or its fences without a ring. The
	owner hands out seqnos in submission order; the device signals them in
	that order, and the completion path records the last one signalled.
*/
typedef struct virtio_gpu_timeline {
	uint64			submitted;	// the last seqno handed out (owner's lock)
	int64			completed;	// the last seqno signalled (atomic)
	int32			pending;	// fenced requests in flight (atomic)
} virtio_gpu_timeline;


struct virtio_gpu_watch {
	virtio_gpu_watch* next;
	virtio_gpu_timeline* timeline;
	uint64 seqno;
	sem_id ready;
};


typedef struct virtio_gpu_request {
	struct virtio_gpu_request*	next;		// in the free list
	addr_t			slot;
	phys_addr_t		slotPhysAddr;
	size_t			cmdSize;
	size_t			responseSize;
	bool			responseInStaging;
	int32			stagingFirst;			// -1 if none
	uint32			stagingCount;
	bool			detached;				// nobody waits: recycled on completion
	int32			done;					// VIRTIO_GPU_REQUEST_*
	virtio_gpu_timeline*	timeline;		// fenced, or NULL
	uint64			seqno;
	ConditionVariable	condition;
	timer			heldAnswer;				// testing: answer held back
	bool			answerHeld;
} virtio_gpu_request;


typedef struct virtio_gpu_hostmem_range {
	struct virtio_gpu_hostmem_range*	next;
	uint64	offset;
	uint64	size;
} virtio_gpu_hostmem_range;


// updates queued for the update thread before they are merged into one
#define VIRTIO_GPU_MAX_PENDING_UPDATES	64


struct virtio_gpu_handle;


// Active heads share one horizontal desktop and one presentation clock.
struct virtio_gpu_layout {
	uint32	width;
	uint32	height;
	uint32	widths[VIRTIO_GPU_MAX_SCANOUTS];
	uint32	heights[VIRTIO_GPU_MAX_SCANOUTS];
};

typedef struct {
	uint32				page;
	display_update_rect	rect;
} virtio_gpu_pending_update;


typedef struct {
	device_node*			node;
	::virtio_device			virtio_device;
	virtio_device_interface*	virtio;

	uint64 					features;

	// Host-visible shared memory region (VIRTIO_GPU_SHM_ID_HOST_VISIBLE),
	// where the device maps blob resources. Zero size if the device has none.
	phys_addr_t				hostVisibleAddress;
	uint64					hostVisibleSize;

	::virtio_queue			controlQueue;
	// serializes the display's state changes (mode, update thread)
	mutex					commandLock;
	int64					fenceId;

	// requests and the staging pool; poolLock guards both, the completion
	// path (in interrupt context) returns to them
	spinlock				poolLock;
	area_id					requestArea;
	addr_t					requestBuffer;
	phys_addr_t				requestPhysAddr;
	virtio_gpu_request*		requests;
	virtio_gpu_request*		freeRequests;
	area_id					stagingArea;
	addr_t					stagingBuffer;
	phys_addr_t				stagingPhysAddr;
	uint32					stagingBitmap[VIRTIO_GPU_STAGING_PAGES / 32];
	ConditionVariable		poolCondition;		// a request or pages freed
	ConditionVariable		fenceCondition;		// a timeline advanced
	int32					asyncErrors;
	int32					abandonedRequests;	// given up on, still with the host
	int32					testHoldCommand;	// testing: answers held back
	bigtime_t				testHoldTime;
	virtio_gpu_watch*		watches;	// protected by poolLock
	team_id					displayTeam;
	uint32					scanout;	// GPU resource, 0 for framebuffer
	uint32					scanoutStride;
	bool					scanoutBlob;

	// the queues, interrupts and buffers above are set up while either the
	// display or the render node is open
	mutex					hwLock;
	int32					hwRefCount;

	uint32					numCapsets;
	virtio_gpu_capset		capsets[VIRTIO_GPU_MAX_CAPSETS];

	// host-visible memory in use by mapped blobs
	mutex					hostmemLock;
	virtio_gpu_hostmem_range*	hostmemRanges;

	int32					nextResourceId;
	int32					nextContextId;
	char					renderName[64];

	::virtio_queue			cursorQueue;

	int						displayResourceId;
	uint32					framebufferWidth;
	uint32					framebufferHeight;
	area_id					framebufferArea;
	addr_t					framebuffer;
	size_t					framebufferSize;
	// What the display resource holds, kept by the update thread, in the
	// backing of the resource after the framebuffer: an update is copied
	// here and goes to the device from here in one transfer. Not there if
	// it couldn't be had.
	area_id					displayCopyArea;
	addr_t					displayCopy;
	size_t					displayCopySize;
	bool					displayCopyValid;
	virtio_gpu_layout		layout;
	uint32					displayWidth;
	uint32					displayHeight;
	// pages of displayHeight rows in the framebuffer, and the one shown
	uint32					pageCount;
	uint32					shownPage;
	bigtime_t				frameInterval;

	// The update thread copies the framebuffer to the display resource:
	// all of the shown page every so often, or, with explicit updates, only
	// what the client that asked for them queues. updateLock guards the
	// queue and the mode, the thread waits on updateCondition.
	thread_id				updateThread;
	bool					updateThreadRunning;
	spinlock				updateLock;
	ConditionVariable		updateCondition;
	struct virtio_gpu_handle*	explicitOwner;		// NULL: automatic
	virtio_gpu_pending_update	pendingUpdates[VIRTIO_GPU_MAX_PENDING_UPDATES];
	uint32					pendingCount;
	bigtime_t				firstPending;			// when the oldest
													// queued update came
	bigtime_t				lastPending;			// and the newest
	bool					pendingFlip;			// a whole new page
	uint32					damageTail;				// the next position to
													// take from the shared
													// damage ring
	int32					readPage;				// -1, or the page the device
													// is being given
	ConditionVariable		readCondition;
	ConditionVariable		drawersCondition;		// drawing on the page
													// shown ended; how
													// much of it there is
													// is counted in
													// sharedInfo
	virtio_gpu_pending_update	drawnUpdates[VIRTIO_GPU_MAX_PENDING_UPDATES];
													// what was drawn while
													// the update thread
													// copied
	bigtime_t				copiedUntil;			// when the newest
													// update it copies came
	bool					copyPostponed;			// the copy was drawn
													// on by a new change:
													// it waits for that
	virtio_gpu_timeline		displayTimeline;
	sem_id					retraceSem;

	// display change events of the host, counted by the config interrupt
	int32					displayEvents;
	ConditionVariable		displayCondition;

	area_id					sharedArea;
	virtio_gpu_shared_info* sharedInfo;

	// The display is set up on the first open and torn down after the last
	// handle is freed; app_server and any accelerant clones share it.
	mutex					openLock;
	int32					openCount;
	char					deviceName[64];	// as published, for clones
} virtio_gpu_driver_info;


typedef struct virtio_gpu_handle {
	virtio_gpu_driver_info*		info;
	team_id						team;
} virtio_gpu_handle;


status_t virtio_gpu_present(virtio_gpu_driver_info* info, uint32 handle,
	uint32 stride, bool blob);
void virtio_gpu_drop_scanout(virtio_gpu_driver_info* info, uint32 handle);
status_t virtio_gpu_acquire_hw(virtio_gpu_driver_info* info);
void virtio_gpu_release_hw(virtio_gpu_driver_info* info);
void virtio_gpu_read_test_settings(virtio_gpu_driver_info* info);

/*!	Queues \a cmd, followed by \a dataSize bytes of \a data (a user address
	when \a userData is set) in a descriptor of their own.

	With a \a response the call waits for the device's answer and copies it
	there. Without one it returns as soon as the command is queued; the
	answer is checked when it arrives, and an error is only logged.

	With a \a timeline the command is fenced: the device answers once the
	host has finished it, and the timeline's \c completed advances to
	\a seqno then. The caller sets the ring index in the header if it uses
	one. The timeline must stay valid until it has no pending requests.
*/
status_t virtio_gpu_submit(virtio_gpu_driver_info* info, const void* cmd,
	size_t cmdSize, const void* data, size_t dataSize, bool userData,
	void* response, size_t responseSize, virtio_gpu_timeline* timeline = NULL,
	uint64 seqno = 0);
status_t virtio_gpu_response_status(const virtio_gpu_ctrl_hdr& response);

static inline bool
virtio_gpu_timeline_signalled(virtio_gpu_timeline* timeline, uint64 seqno)
{
	return (uint64)atomic_get64(&timeline->completed) >= seqno;
}

extern struct device_module_info gVirtioGpuRender;


#endif	// VIRTIO_GPU_H

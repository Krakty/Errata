/*
 * Copyright 2023, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H


#include <graphic_driver.h>
#include <lock.h>
#include <virtio.h>
#include <virtio_info.h>

#include "viogpu.h"


#define VIRTIO_GPU_DEVICE_MODULE_NAME "drivers/graphics/virtio_gpu/device_v1"
#define VIRTIO_GPU_RENDER_MODULE_NAME "drivers/graphics/virtio_gpu/render_v1"

#define VIRTIO_GPU_COMMAND_AREA_SIZE	(64 * 1024)
#define VIRTIO_GPU_STAGING_SIZE			(1024 * 1024)
#define VIRTIO_GPU_MAX_CAPSETS			8
// render node resources; the display's IDs count up from 1
#define VIRTIO_GPU_FIRST_RENDER_RESOURCE	0x10000

#define VIRTIO_GPU_FLAG_INFO_RING_IDX	(1 << 1)


typedef struct {
	uint32	id;
	uint32	maxVersion;
	uint32	maxSize;
} virtio_gpu_capset;


typedef struct virtio_gpu_hostmem_range {
	struct virtio_gpu_hostmem_range*	next;
	uint64	offset;
	uint64	size;
} virtio_gpu_hostmem_range;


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
	mutex					commandLock;
	area_id					commandArea;
	addr_t					commandBuffer;
	phys_addr_t				commandPhysAddr;
	sem_id					commandDone;
	uint64					fenceId;
	// for trailing command data (SUBMIT_3D streams, backing entries), also
	// protected by the commandLock
	area_id					stagingArea;
	addr_t					stagingBuffer;
	phys_addr_t				stagingPhysAddr;

	// the queues, interrupts and buffers above are set up while either the
	// display or the render node is open
	mutex					hwLock;
	int32					hwRefCount;

	uint32					numCapsets;
	virtio_gpu_capset		capsets[VIRTIO_GPU_MAX_CAPSETS];

	// host-visible memory in use by mapped blobs; commandLock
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
	uint32					displayWidth;
	uint32					displayHeight;

	thread_id				updateThread;
	bool					updateThreadRunning;

	area_id					sharedArea;
	virtio_gpu_shared_info* sharedInfo;

	// The display is set up on the first open and torn down after the last
	// handle is freed; app_server and any accelerant clones share it.
	mutex					openLock;
	int32					openCount;
	char					deviceName[64];	// as published, for clones
} virtio_gpu_driver_info;


typedef struct {
	virtio_gpu_driver_info*		info;
} virtio_gpu_handle;


status_t virtio_gpu_acquire_hw(virtio_gpu_driver_info* info);
void virtio_gpu_release_hw(virtio_gpu_driver_info* info);

/*!	Sends \a cmd, followed by \a extraSize bytes of the staging buffer when
	not 0, and waits for \a response. Called with the commandLock held.
*/
status_t virtio_gpu_send_cmd_ex(virtio_gpu_driver_info* info, void* cmd,
	size_t cmdSize, void* response, size_t responseSize, size_t extraSize,
	bool fence);
status_t virtio_gpu_response_status(const virtio_gpu_ctrl_hdr& response);

extern struct device_module_info gVirtioGpuRender;


#endif	// VIRTIO_GPU_H

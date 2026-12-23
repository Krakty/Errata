/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 *
 * Constants and structure layouts follow Linux's include/uapi/drm/virtgpu_drm.h:
 *
 * Copyright 2013 Red Hat
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * The close-handle and sync object layouts follow Linux's include/uapi/drm/drm.h
 * (SPDX-License-Identifier: MIT):
 *
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * All rights reserved.
 *
 * The virtio-gpu render node, /dev/gpu/virtio_gpu/<n>: 3D (virgl, venus)
 * contexts for userland drivers such as Mesa's virgl.
 *
 * Every request takes the same structure as the Linux virtio-gpu DRM ioctl
 * of the same name (include/uapi/drm/virtgpu_drm.h), byte for byte, so a
 * driver written for Linux needs only its ioctl numbers translated. The
 * ioctl length argument is the size of the caller's structure: callers built
 * against an older, shorter structure are accepted, the missing fields read
 * as zero.
 *
 * Differences from Linux:
 * - Buffer handles are the host resource IDs (bo_handle == res_handle).
 * - VIRTGPU_RENDER_MAP maps the buffer into the calling team itself and
 *   returns the area and its address; there is no mmap() on devices.
 * - Fences are sync objects of the opening team, named by handles that
 *   VIRTGPU_RENDER_SYNCOBJ_* manage as Linux's DRM_IOCTL_SYNCOBJ_* do
 *   (binary sync objects only, no timeline points). Every EXECBUFFER is
 *   fenced, on the context's ring ring_idx with VIRTGPU_EXECBUF_RING_IDX,
 *   and returns without waiting for the host.
 * - There are no sync files: where Linux takes or returns a sync file
 *   descriptor (EXECBUFFER's fence_fd with VIRTGPU_EXECBUF_FENCE_FD_IN or
 *   _OUT), a sync object handle stands in. One returned by FENCE_FD_OUT is
 *   the caller's to destroy with VIRTGPU_RENDER_SYNCOBJ_DESTROY.
 * - An EXECBUFFER whose in-fences (in_syncobjs, FENCE_FD_IN) belong to
 *   another ring and have not signalled yet waits for them before it
 *   queues its commands; Linux queues them once they have signalled.
 * - Syncobj timeouts are absolute, in nanoseconds of system_time() (which
 *   is what CLOCK_MONOTONIC counts), as Linux's are of CLOCK_MONOTONIC.
 * - SHARE grants one other team a GPU-only attachment. No global GEM
 *   names, PRIME file descriptors or sync object export.
 */
#ifndef _VIRTGPU_RENDER_H
#define _VIRTGPU_RENDER_H


#include <Drivers.h>


#define VIRTGPU_RENDER_DEVICE_DIRECTORY	"/dev/gpu/virtio_gpu"
// 2: fences (sync objects, asynchronous EXECBUFFER)
#define VIRTGPU_RENDER_IOCTL_VERSION	2


enum {
	VIRTGPU_RENDER_GET_VERSION = B_DEVICE_OP_CODES_END + 0x7600,
	VIRTGPU_RENDER_MAP,
	VIRTGPU_RENDER_EXECBUFFER,
	VIRTGPU_RENDER_GETPARAM,
	VIRTGPU_RENDER_RESOURCE_CREATE,
	VIRTGPU_RENDER_RESOURCE_INFO,
	VIRTGPU_RENDER_TRANSFER_FROM_HOST,
	VIRTGPU_RENDER_TRANSFER_TO_HOST,
	VIRTGPU_RENDER_WAIT,
	VIRTGPU_RENDER_GET_CAPS,
	VIRTGPU_RENDER_RESOURCE_CREATE_BLOB,
	VIRTGPU_RENDER_CONTEXT_INIT,
	VIRTGPU_RENDER_CLOSE_HANDLE,
	// version 2
	VIRTGPU_RENDER_SYNCOBJ_CREATE,
	VIRTGPU_RENDER_SYNCOBJ_DESTROY,
	VIRTGPU_RENDER_SYNCOBJ_WAIT,
	VIRTGPU_RENDER_SYNCOBJ_RESET,
	VIRTGPU_RENDER_SYNCOBJ_SIGNAL,
	VIRTGPU_RENDER_SYNCOBJ_TRANSFER,
	VIRTGPU_RENDER_SYNCOBJ_QUERY,
	VIRTGPU_RENDER_SHARE,
	VIRTGPU_RENDER_IMPORT,
	VIRTGPU_RENDER_PRESENT,
	VIRTGPU_RENDER_SHARE_ASYNC,
};


#define VIRTGPU_EXECBUF_FENCE_FD_IN		0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT	0x02
#define VIRTGPU_EXECBUF_RING_IDX		0x04

#define VIRTGPU_PARAM_3D_FEATURES			1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX		2
#define VIRTGPU_PARAM_RESOURCE_BLOB			3
#define VIRTGPU_PARAM_HOST_VISIBLE			4
#define VIRTGPU_PARAM_CROSS_DEVICE			5
#define VIRTGPU_PARAM_CONTEXT_INIT			6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs	7
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME	8

#define VIRTGPU_WAIT_NOWAIT	1

#define VIRTGPU_SYNCOBJ_CREATE_SIGNALED				(1 << 0)
#define VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_ALL			(1 << 0)
#define VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT	(1 << 1)
#define VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE	(1 << 2)
// in drm_virtgpu_execbuffer_syncobj.flags: reset an in-fence once waited for
#define VIRTGPU_EXECBUF_SYNCOBJ_RESET				0x01

#define VIRTGPU_BLOB_MEM_GUEST			0x0001
#define VIRTGPU_BLOB_MEM_HOST3D			0x0002
#define VIRTGPU_BLOB_MEM_HOST3D_GUEST	0x0003

#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE		0x0001
#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE		0x0002
#define VIRTGPU_BLOB_FLAG_USE_CROSS_DEVICE	0x0004

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID			0x0001
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS			0x0002
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK	0x0003
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME		0x0004


// VIRTGPU_RENDER_GET_VERSION: the client says which version it was built
// for, and the node answers the one it will speak with it: the lower of
// the two. Clients from before version 2 leave client_version 0 and get
// version 1: no sync objects, and EXECBUFFER refuses the FENCE_FD flags.
struct virtgpu_render_version {
	uint32	version;		// out
	uint32	client_version;	// in: VIRTGPU_RENDER_IOCTL_VERSION, or 0
};

// VIRTGPU_RENDER_MAP: drm_virtgpu_map's layout, but "offset" is the address
// in the calling team, "area" the area the kernel created there for it.
// Unmapped by VIRTGPU_RENDER_CLOSE_HANDLE (do not delete the area).
struct virtgpu_render_map {
	uint64	address;		// out
	uint32	handle;			// in
	int32	area;			// out
};

struct virtgpu_render_execbuffer {
	uint32	flags;
	uint32	size;
	uint64	command;		// user pointer
	uint64	bo_handles;		// user pointer to uint32[num_bo_handles]
	uint32	num_bo_handles;
	int32	fence_fd;
	uint32	ring_idx;
	uint32	syncobj_stride;
	uint32	num_in_syncobjs;
	uint32	num_out_syncobjs;
	uint64	in_syncobjs;
	uint64	out_syncobjs;
};

// in_syncobjs and out_syncobjs, syncobj_stride bytes apart
struct virtgpu_render_execbuffer_syncobj {
	uint32	handle;
	uint32	flags;
	uint64	point;			// must be 0
};

struct virtgpu_render_getparam {
	uint64	param;
	uint64	value;			// user pointer to an int (as in Linux)
};

struct virtgpu_render_resource_create {
	uint32	target;
	uint32	format;
	uint32	bind;
	uint32	width;
	uint32	height;
	uint32	depth;
	uint32	array_size;
	uint32	last_level;
	uint32	nr_samples;
	uint32	flags;
	uint32	bo_handle;		// out
	uint32	res_handle;		// out
	uint32	size;			// in: size of the guest backing
	uint32	stride;
};

struct virtgpu_render_resource_info {
	uint32	bo_handle;
	uint32	res_handle;		// out
	uint32	size;			// out
	uint32	blob_mem;		// out
};

struct virtgpu_render_box {
	uint32	x;
	uint32	y;
	uint32	z;
	uint32	w;
	uint32	h;
	uint32	d;
};

struct virtgpu_render_transfer {
	uint32	bo_handle;
	struct virtgpu_render_box box;
	uint32	level;
	uint32	offset;
	uint32	stride;
	uint32	layer_stride;
};

struct virtgpu_render_wait {
	uint32	handle;
	uint32	flags;
};

struct virtgpu_render_get_caps {
	uint32	cap_set_id;
	uint32	cap_set_ver;
	uint64	addr;			// user pointer
	uint32	size;
	uint32	pad;
};

struct virtgpu_render_resource_create_blob {
	uint32	blob_mem;
	uint32	blob_flags;
	uint32	bo_handle;		// out
	uint32	res_handle;		// out
	uint64	size;
	uint32	pad;
	uint32	cmd_size;
	uint64	cmd;			// user pointer, submitted before the blob
	uint64	blob_id;
	uint32	blob_hints;
	uint32	pad2;
};

struct virtgpu_render_context_set_param {
	uint64	param;
	uint64	value;
};

struct virtgpu_render_context_init {
	uint32	num_params;
	uint32	pad;
	uint64	ctx_set_params;	// user pointer to virtgpu_render_context_set_param[]
};

// SHARE: allow one import by team after the producer has finished its
// writes. Set team to -1 to withdraw an unused grant. IMPORT: team names
// the producer. The imported handle is closed like any other handle.
struct virtgpu_render_share {
	uint32	handle;
	int32	team;
	uint32	acquire;	// optional producer syncobj
	uint32	ready;		// IMPORT wakeup semaphore for an asynchronous grant
};


// The display owner presents a completed GPU surface, or passes handle 0
// to return to the framebuffer. B_WOULD_BLOCK arms a one-shot wakeup.
struct virtgpu_render_present {
	uint32	handle;
	uint32	stride;
	uint32	width;
	uint32	height;
	int32	ready;
};

// VIRTGPU_RENDER_CLOSE_HANDLE: drm_gem_close's layout.
struct virtgpu_render_close_handle {
	uint32	handle;
	uint32	pad;
};

// VIRTGPU_RENDER_SYNCOBJ_CREATE, _DESTROY: drm_syncobj_create's and
// drm_syncobj_destroy's layout
struct virtgpu_render_syncobj_create {
	uint32	handle;			// out (in for DESTROY)
	uint32	flags;
};

// VIRTGPU_RENDER_SYNCOBJ_WAIT: drm_syncobj_wait's layout
struct virtgpu_render_syncobj_wait {
	uint64	handles;		// user pointer to uint32[count_handles]
	int64	timeout_nsec;	// absolute, system_time() * 1000
	uint32	count_handles;
	uint32	flags;
	uint32	first_signaled;	// out: with neither WAIT_ALL
	uint32	pad;
	uint64	deadline_nsec;	// ignored
};

// VIRTGPU_RENDER_SYNCOBJ_RESET, _SIGNAL: drm_syncobj_array's layout
struct virtgpu_render_syncobj_array {
	uint64	handles;		// user pointer to uint32[count_handles]
	uint32	count_handles;
	uint32	pad;
};

// VIRTGPU_RENDER_SYNCOBJ_TRANSFER: drm_syncobj_transfer's layout; the
// destination gets the source's fence
struct virtgpu_render_syncobj_transfer {
	uint32	src_handle;
	uint32	dst_handle;
	uint64	src_point;		// must be 0
	uint64	dst_point;		// must be 0
	uint32	flags;
	uint32	pad;
};

// VIRTGPU_RENDER_SYNCOBJ_QUERY: drm_syncobj_timeline_array's layout; binary
// sync objects have no points, and report 0 as on Linux
struct virtgpu_render_syncobj_query {
	uint64	handles;		// user pointer to uint32[count_handles]
	uint64	points;			// user pointer to uint64[count_handles], out
	uint32	count_handles;
	uint32	flags;
};


#ifdef __cplusplus
#if __cplusplus < 201103L
#	define VIRTGPU_SIZE_CHECK(expr, name) typedef char name[(expr) ? 1 : -1]
#else
#	define VIRTGPU_SIZE_CHECK(expr, name) static_assert(expr, #name)
#endif
// The Linux sizes, so that the structures stay interchangeable.
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_map) == 16, check_drm_virtgpu_map);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_execbuffer) == 64,
	check_drm_virtgpu_execbuffer);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_getparam) == 16, check_drm_virtgpu_getparam);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_resource_create) == 56,
	check_drm_virtgpu_resource_create);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_resource_info) == 16,
	check_drm_virtgpu_resource_info);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_transfer) == 44,
	check_drm_virtgpu_3d_transfer_to_host);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_wait) == 8, check_drm_virtgpu_3d_wait);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_get_caps) == 24, check_drm_virtgpu_get_caps);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_resource_create_blob) == 56,
	check_drm_virtgpu_resource_create_blob);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_context_init) == 16,
	check_drm_virtgpu_context_init);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_execbuffer_syncobj) == 16,
	check_drm_virtgpu_execbuffer_syncobj);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_syncobj_wait) == 40, check_drm_syncobj_wait);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_syncobj_array) == 16,
	check_drm_syncobj_array);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_syncobj_transfer) == 32,
	check_drm_syncobj_transfer);
VIRTGPU_SIZE_CHECK(sizeof(virtgpu_render_syncobj_query) == 24,
	check_drm_syncobj_timeline_array);
#undef VIRTGPU_SIZE_CHECK
#endif


#endif	// _VIRTGPU_RENDER_H

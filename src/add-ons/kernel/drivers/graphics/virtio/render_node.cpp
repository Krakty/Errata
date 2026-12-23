/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */


// The render node, /dev/gpu/virtio_gpu/<n>: one 3D context per open file,
// driven through the requests in <virtgpu_render.h>, which mirror the Linux
// virtio-gpu DRM ioctls. The context may be virgl's, venus' or a DRM native
// context (amdgpu and others, capset VIRTIO_GPU_CAPSET_DRM): the node passes
// their command streams through without looking into them.
//
// The host processes the control queue in order, and many commands may be
// in flight. EXECBUFFER is fenced and returns once its commands are queued:
// with VIRTGPU_EXECBUF_RING_IDX the fence is on that ring of the context
// (VIRTIO_GPU_FLAG_INFO_RING_IDX), otherwise on the context's own timeline
// of global fences. Each timeline counts seqnos; the control queue's
// interrupt records the last one the host signalled. Fences reach userland
// as sync objects (binary, as Linux's DRM syncobjs), and buffers remember
// the last fence of the submissions that used them, for VIRTGPU_RENDER_WAIT.
//
// Buffers belong to the team that opened the file: requests from any other
// team (a fork()ed child, say) are refused, and their CPU mappings are areas
// the kernel creates in that team and deletes when the handle is closed.


#include <new>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AutoDeleter.h>
#include <kernel.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <virtgpu_render.h>

#include "virtio_gpu.h"


#define DEVICE_NAME "virtio_gpu"
//#define TRACE_RENDER_NODE
#ifdef TRACE_RENDER_NODE
#	define TRACE(x...) dprintf(DEVICE_NAME " render: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("\33[33m" DEVICE_NAME " render:\33[0m " x)

#define MAX_BO_HANDLES		65536
#define MAX_SYNCOBJS		(1 << 20)
#define MAX_FENCES			256		// sync objects of one request
#define MAX_RINGS			64


// A point on one of the client's timelines. Seqno 0 is always signalled,
// FENCE_NEVER never is.
#define FENCE_NEVER			UINT64_MAX
struct render_fence {
	uint32			timeline;
	uint64			seqno;
};


struct render_syncobj {
	bool			hasFence;
	render_fence	fence;
};


struct render_client;


struct render_bo {
	virtio_gpu_watch watch;
	bool			presented;
	bool			asyncGrant;
	render_fence	acquire;
	render_bo*		original;		// GPU-only import, no mappings
	int32			references;
	render_bo*		nextGrant;
	render_client*	owner;
	team_id			recipient;
	render_bo*		next;
	uint32			handle;			// == the host resource ID
	uint32			blobMem;		// 0 for RESOURCE_CREATE resources
	size_t			size;

	area_id			kernelArea;		// guest backing, or -1
	bool			hostMapped;		// mapped into the host-visible region
	uint64			hostOffset;
	uint32			mapInfo;

	area_id			teamArea;		// the client's mapping, or -1
	void*			teamAddress;

	render_fence	fence;			// the last submission that used it
};


static mutex sGrantLock = MUTEX_INITIALIZER("virtio_gpu grants");
static render_bo* sGrants;


struct render_client {
	uint32			capset;
	virtio_gpu_driver_info*	info;
	team_id			team;
	mutex			lock;

	uint32			contextId;		// 0 until created
	bool			contextCreated;
	uint32			numRings;
	uint32			version;		// spoken with the client (GET_VERSION)

	// numRings + 1 of them, once the context exists: one per ring, and the
	// last for fences without a ring
	virtio_gpu_timeline*	timelines;
	uint32			timelineCount;

	render_syncobj**	syncobjs;	// handle - 1 -> object, or NULL
	uint32			syncobjSlots;

	render_bo*		bos;
};


//	#pragma mark - host-visible memory


/*!	First fit in the host-visible region, page aligned. Called with the
	hostmemLock held.
*/
static status_t
hostmem_alloc(virtio_gpu_driver_info* info, uint64 size, uint64* _offset)
{
	virtio_gpu_hostmem_range* range = (virtio_gpu_hostmem_range*)malloc(
		sizeof(virtio_gpu_hostmem_range));
	if (range == NULL)
		return B_NO_MEMORY;

	uint64 offset = 0;
	virtio_gpu_hostmem_range** link = &info->hostmemRanges;
	while (*link != NULL) {
		if ((*link)->offset - offset >= size)
			break;
		offset = (*link)->offset + (*link)->size;
		link = &(*link)->next;
	}
	if (offset + size > info->hostVisibleSize || offset + size < offset) {
		free(range);
		return B_NO_MEMORY;
	}

	range->offset = offset;
	range->size = size;
	range->next = *link;
	*link = range;
	*_offset = offset;
	return B_OK;
}


static void
hostmem_free(virtio_gpu_driver_info* info, uint64 offset)
{
	virtio_gpu_hostmem_range** link = &info->hostmemRanges;
	while (*link != NULL) {
		if ((*link)->offset == offset) {
			virtio_gpu_hostmem_range* range = *link;
			*link = range->next;
			free(range);
			return;
		}
		link = &(*link)->next;
	}
}


//	#pragma mark - fences


static inline bool
fence_signalled(render_client* client, const render_fence& fence)
{
	if (fence.seqno == 0)
		return true;
	if (fence.seqno == FENCE_NEVER)
		return false;
	return virtio_gpu_timeline_signalled(
		&client->timelines[fence.timeline], fence.seqno);
}


/*!	Waits for all of \a fences (or any, unless \a all) until the absolute
	\a timeout. Called without the client's lock: the timelines stay put for
	the life of the client.
*/
static status_t
wait_fences(render_client* client, const render_fence* fences, uint32 count,
	bool all, bigtime_t timeout, uint32* _first = NULL)
{
	virtio_gpu_driver_info* info = client->info;
	while (true) {
		ConditionVariableEntry entry;
		info->fenceCondition.Add(&entry);

		uint32 signalled = 0;
		for (uint32 i = 0; i < count; i++) {
			if (fence_signalled(client, fences[i])) {
				if (!all) {
					if (_first != NULL)
						*_first = i;
					return B_OK;
				}
				signalled++;
			}
		}
		if (count == 0 || (all && signalled == count))
			return B_OK;
		if (timeout != B_INFINITE_TIMEOUT && system_time() >= timeout)
			return B_TIMED_OUT;

		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT,
			timeout);
		if (status == B_INTERRUPTED)
			return status;
	}
}


static status_t
wait_fence(render_client* client, const render_fence& fence,
	bigtime_t timeout = B_INFINITE_TIMEOUT)
{
	return wait_fences(client, &fence, 1, true, timeout);
}


/*!	Waits for the client's fenced requests to finish, before its timelines
	go away.
*/
static void
drain_timelines(render_client* client)
{
	virtio_gpu_driver_info* info = client->info;
	bigtime_t start = system_time();
	bool warned = false;
	for (uint32 i = 0; i < client->timelineCount; i++) {
		while (atomic_get(&client->timelines[i].pending) > 0) {
			ConditionVariableEntry entry;
			info->fenceCondition.Add(&entry);
			if (atomic_get(&client->timelines[i].pending) == 0)
				break;
			entry.Wait(B_RELATIVE_TIMEOUT, 100000);
			if (!warned && system_time() - start > 5000000) {
				ERROR("context %" B_PRIu32 ": fences pending after 5 s\n",
					client->contextId);
				warned = true;
			}
		}
	}
}


//	#pragma mark - sync objects (client's lock held)


static render_syncobj*
find_syncobj(render_client* client, uint32 handle)
{
	if (handle == 0 || handle > client->syncobjSlots)
		return NULL;
	return client->syncobjs[handle - 1];
}


static status_t
new_syncobj(render_client* client, uint32* _handle, render_syncobj** _object)
{
	uint32 slot = 0;
	while (slot < client->syncobjSlots && client->syncobjs[slot] != NULL)
		slot++;
	if (slot == client->syncobjSlots) {
		uint32 slots = max_c(client->syncobjSlots * 2, 64u);
		if (slots > MAX_SYNCOBJS)
			return B_NO_MEMORY;
		render_syncobj** syncobjs = (render_syncobj**)realloc(
			client->syncobjs, slots * sizeof(render_syncobj*));
		if (syncobjs == NULL)
			return B_NO_MEMORY;
		memset(syncobjs + client->syncobjSlots, 0,
			(slots - client->syncobjSlots) * sizeof(render_syncobj*));
		client->syncobjs = syncobjs;
		client->syncobjSlots = slots;
	}

	render_syncobj* object = (render_syncobj*)calloc(1,
		sizeof(render_syncobj));
	if (object == NULL)
		return B_NO_MEMORY;
	client->syncobjs[slot] = object;
	*_handle = slot + 1;
	if (_object != NULL)
		*_object = object;
	return B_OK;
}


static status_t
copy_handles_in(const struct virtgpu_render_syncobj_array& request,
	uint32* handles)
{
	if (request.count_handles == 0 || request.count_handles > MAX_FENCES)
		return B_BAD_VALUE;
	const void* source = (const void*)(addr_t)request.handles;
	if (!IS_USER_ADDRESS(source)
		|| user_memcpy(handles, source, request.count_handles * sizeof(uint32))
			!= B_OK) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


//	#pragma mark - host commands


static status_t
send_nodata(virtio_gpu_driver_info* info, const void* cmd, size_t size,
	const void* data = NULL, size_t dataSize = 0, bool userData = false)
{
	virtio_gpu_ctrl_hdr response = {};
	status_t status = virtio_gpu_submit(info, cmd, size, data, dataSize,
		userData, &response, sizeof(response));
	if (status != B_OK)
		return status;
	status = virtio_gpu_response_status(response);
	if (status != B_OK) {
		ERROR("command %#" B_PRIx32 " failed: %#" B_PRIx32 "\n",
			((const virtio_gpu_ctrl_hdr*)cmd)->type, response.type);
	}
	return status;
}


/*!	Queues a command whose answer nobody waits for; a failure is logged. */
static status_t
send_async(virtio_gpu_driver_info* info, const void* cmd, size_t size,
	const void* data = NULL, size_t dataSize = 0, bool userData = false)
{
	return virtio_gpu_submit(info, cmd, size, data, dataSize, userData, NULL,
		0);
}


static status_t
create_context(render_client* client, uint32 capsetId, uint32 numRings)
{
	virtio_gpu_driver_info* info = client->info;

	virtio_gpu_timeline* timelines = (virtio_gpu_timeline*)calloc(
		numRings + 1, sizeof(virtio_gpu_timeline));
	if (timelines == NULL)
		return B_NO_MEMORY;

	struct virtio_gpu_ctx_create request = {};
	request.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
	request.hdr.ctx_id = client->contextId;
	if ((info->features & VIRTIO_GPU_F_CONTEXT_INIT) != 0)
		request.context_init = capsetId & VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK;
	int length = snprintf(request.debug_name, sizeof(request.debug_name),
		"team %" B_PRId32, client->team);
	request.nlen = length;

	status_t status = send_nodata(info, &request, sizeof(request));
	if (status != B_OK) {
		free(timelines);
		return status;
	}

	client->capset = capsetId;
	client->numRings = numRings;
	client->timelines = timelines;
	client->timelineCount = numRings + 1;
	client->contextCreated = true;
	TRACE("context %" B_PRIu32 ": capset %" B_PRIu32 ", %" B_PRIu32
		" rings\n", client->contextId, capsetId, numRings);
	return B_OK;
}


/*!	Linux creates a client's context on its first use, if it did not ask for
	a particular one with CONTEXT_INIT; so does this. Called with the client's
	lock held.
*/
static status_t
ensure_context(render_client* client)
{
	if (client->contextCreated)
		return B_OK;
	return create_context(client, 0, 0);
}


static status_t
ctx_resource(render_client* client, uint32 type, uint32 resourceId,
	bool wait)
{
	struct virtio_gpu_ctx_resource request = {};
	request.hdr.type = type;
	request.hdr.ctx_id = client->contextId;
	request.resource_id = resourceId;
	if (wait)
		return send_nodata(client->info, &request, sizeof(request));
	return send_async(client->info, &request, sizeof(request));
}


/*!	Returns the memory entries of the buffer's guest backing, in a buffer
	the caller frees.
*/
static status_t
backing_entries(render_bo* bo, virtio_gpu_mem_entry** _entries,
	uint32* _count)
{
	area_info areaInfo;
	status_t status = get_area_info(bo->kernelArea, &areaInfo);
	if (status != B_OK)
		return status;
	void* address = areaInfo.address;

	const uint32 maxEntries = VIRTIO_GPU_STAGING_SIZE / sizeof(virtio_gpu_mem_entry);
	uint32 capacity = min_c(bo->size / B_PAGE_SIZE, maxEntries);
	virtio_gpu_mem_entry* entries = (virtio_gpu_mem_entry*)malloc(
		capacity * sizeof(virtio_gpu_mem_entry));
	if (entries == NULL)
		return B_NO_MEMORY;
	uint32 count = 0;

	size_t offset = 0;
	while (offset < bo->size) {
		physical_entry runs[32];
		uint32 runCount = 32;
		status = get_memory_map_etc(B_SYSTEM_TEAM, (uint8*)address + offset,
			bo->size - offset, runs, &runCount);
		if (status != B_OK && status != B_BUFFER_OVERFLOW)
			break;
		if (runCount == 0) {
			status = B_ERROR;
			break;
		}
		status = B_OK;

		for (uint32 i = 0; i < runCount; i++) {
			if (count > 0 && entries[count - 1].addr + entries[count - 1].length
					== runs[i].address) {
				entries[count - 1].length += runs[i].size;
			} else {
				if (count == capacity) {
					status = B_NO_MEMORY;
					break;
				}
				entries[count].addr = runs[i].address;
				entries[count].length = runs[i].size;
				entries[count].padding = 0;
				count++;
			}
			offset += runs[i].size;
		}
		if (status != B_OK)
			break;
	}

	if (status != B_OK) {
		free(entries);
		return status;
	}
	*_entries = entries;
	*_count = count;
	return B_OK;
}


static status_t
attach_backing(virtio_gpu_driver_info* info, render_bo* bo)
{
	virtio_gpu_mem_entry* entries;
	uint32 count;
	status_t status = backing_entries(bo, &entries, &count);
	if (status != B_OK)
		return status;

	struct virtio_gpu_resource_attach_backing request = {};
	request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
	request.resource_id = bo->handle;
	request.nr_entries = count;
	status = send_nodata(info, &request, sizeof(request), entries,
		count * sizeof(virtio_gpu_mem_entry));
	free(entries);
	return status;
}


static status_t
unref_resource(virtio_gpu_driver_info* info, uint32 resourceId, bool wait)
{
	struct virtio_gpu_resource_unref request = {};
	request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
	request.resource_id = resourceId;
	if (wait)
		return send_nodata(info, &request, sizeof(request));
	return send_async(info, &request, sizeof(request));
}


//	#pragma mark - buffers


static render_bo*
find_bo(render_client* client, uint32 handle)
{
	for (render_bo* bo = client->bos; bo != NULL; bo = bo->next) {
		if (bo->handle == handle)
			return bo;
	}
	return NULL;
}


static render_bo*
new_bo(virtio_gpu_driver_info* info, size_t size, bool guestBacking)
{
	render_bo* bo = (render_bo*)calloc(1, sizeof(render_bo));
	if (bo == NULL)
		return NULL;

	bo->references = 1;
	bo->size = ROUNDUP(size, B_PAGE_SIZE);
	bo->kernelArea = -1;
	bo->teamArea = -1;
	bo->handle = atomic_add(&info->nextResourceId, 1);

	if (guestBacking) {
		void* address;
		// zeroed: the VM clears the pages of a new area
		bo->kernelArea = create_area("virtio_gpu bo", &address,
			B_ANY_KERNEL_ADDRESS, bo->size, B_FULL_LOCK,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (bo->kernelArea < 0) {
			free(bo);
			return NULL;
		}
	}
	return bo;
}


static void
release_backing(virtio_gpu_driver_info* info, render_bo* bo)
{
	if (atomic_add(&bo->references, -1) != 1)
		return;

	if (bo->hostMapped) {
		struct virtio_gpu_resource_unmap_blob request = {};
		request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
		request.resource_id = bo->handle;
		if (send_nodata(info, &request, sizeof(request)) == B_OK) {
			MutexLocker hostmemLocker(&info->hostmemLock);
			hostmem_free(info, bo->hostOffset);
		}
		// otherwise the host may still have memory there: leak the range
	}

	if (bo->kernelArea >= 0) {
		// the backing must outlive the resource on the host
		unref_resource(info, bo->handle, true);
		delete_area(bo->kernelArea);
	} else
		unref_resource(info, bo->handle, false);
	free(bo);
}


// Protected by sGrantLock. Only an open producer handle may be listed.
static void
revoke_grant(render_bo* bo)
{
	if (bo->owner == NULL)
		return;
	render_bo** link = &sGrants;
	while (*link != bo)
		link = &(*link)->nextGrant;
	*link = bo->nextGrant;
	bo->owner = NULL;
}


static void
cancel_watch(virtio_gpu_driver_info* info, virtio_gpu_watch* watch)
{
	InterruptsSpinLocker locker(info->poolLock);
	if (watch->timeline == NULL)
		return;
	virtio_gpu_watch** link = &info->watches;
	while (*link != watch)
		link = &(*link)->next;
	*link = watch->next;
	watch->timeline = NULL;
	release_sem_etc(watch->ready, 1, B_DO_NOT_RESCHEDULE);
}


static status_t
watch_fence(render_client* client, render_bo* bo, const render_fence& fence,
	sem_id ready)
{
	virtio_gpu_driver_info* info = client->info;
	InterruptsSpinLocker locker(info->poolLock);
	if (fence_signalled(client, fence))
		return B_OK;
	virtio_gpu_watch& watch = bo->watch;
	if (watch.timeline != NULL)
		return watch.ready == ready ? B_WOULD_BLOCK : B_BUSY;

	watch.timeline = &client->timelines[fence.timeline];
	watch.seqno = fence.seqno;
	watch.ready = ready;
	watch.next = info->watches;
	info->watches = &watch;
	return B_WOULD_BLOCK;
}


/*!	Releases everything a buffer holds, on the host as well, once the host
	is done with it. The buffer must not be in the client's list any more.
	Called with the client's lock held.
*/
static void
destroy_bo(render_client* client, render_bo* bo)
{
	virtio_gpu_driver_info* info = client->info;

	if (bo->original == NULL) {
		MutexLocker locker(&sGrantLock);
		revoke_grant(bo);
	}

	cancel_watch(info, &bo->watch);
	if (bo->presented)
		virtio_gpu_drop_scanout(info, bo->handle);

	if (bo->teamArea >= 0)
		vm_delete_area(client->team, bo->teamArea, true);

	// Submissions still running may use it (the host keeps its own
	// references, but its guest backing must stay until they are done).
	if (bo->fence.seqno != 0
		&& wait_fence(client, bo->fence, system_time() + 10000000)
			!= B_OK) {
		ERROR("resource %" B_PRIu32 ": still busy, released anyway\n",
			bo->handle);
	}

	if (client->contextCreated)
		ctx_resource(client, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, bo->handle,
			false);
	// The original backing stays pinned until all contexts detach, even
	// when the producer exits before the consumer.
	if (bo->original != NULL) {
		render_bo* original = bo->original;
		free(bo);
		bo = original;
	}
	release_backing(info, bo);
}


//	#pragma mark - requests


template<typename Type>
static status_t
copy_request_in(Type& request, const void* buffer, size_t length)
{
	memset(&request, 0, sizeof(request));
	if (length > sizeof(request))
		length = sizeof(request);
	if (buffer == NULL || !IS_USER_ADDRESS(buffer))
		return B_BAD_ADDRESS;
	return user_memcpy(&request, buffer, length);
}


template<typename Type>
static status_t
copy_request_out(void* buffer, const Type& request, size_t length)
{
	if (length > sizeof(request))
		length = sizeof(request);
	return user_memcpy(buffer, &request, length);
}


static status_t
render_getparam(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_getparam request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	int value;
	switch (request.param) {
		case VIRTGPU_PARAM_3D_FEATURES:
			value = (info->features & VIRTIO_GPU_F_VIRGL) != 0;
			break;
		case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
			value = 1;
			break;
		case VIRTGPU_PARAM_RESOURCE_BLOB:
			value = (info->features & VIRTIO_GPU_F_RESOURCE_BLOB) != 0;
			break;
		case VIRTGPU_PARAM_HOST_VISIBLE:
			value = info->hostVisibleSize != 0;
			break;
		case VIRTGPU_PARAM_CROSS_DEVICE:
			value = 0;
			break;
		case VIRTGPU_PARAM_CONTEXT_INIT:
			value = (info->features & VIRTIO_GPU_F_CONTEXT_INIT) != 0;
			break;
		case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
			value = 0;
			for (uint32 i = 0; i < info->numCapsets; i++) {
				if (info->capsets[i].id < 32)
					value |= 1 << info->capsets[i].id;
			}
			break;
		case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
			value = 0;
			break;
		default:
			return B_BAD_VALUE;
	}

	void* target = (void*)(addr_t)request.value;
	if (!IS_USER_ADDRESS(target))
		return B_BAD_ADDRESS;
	return user_memcpy(target, &value, sizeof(value));
}


static status_t
render_get_caps(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_get_caps request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	const virtio_gpu_capset* capset = NULL;
	for (uint32 i = 0; i < info->numCapsets; i++) {
		if (info->capsets[i].id == request.cap_set_id) {
			capset = &info->capsets[i];
			break;
		}
	}
	if (capset == NULL || request.cap_set_ver > capset->maxVersion)
		return B_BAD_VALUE;

	size_t responseSize = sizeof(virtio_gpu_resp_capset) + capset->maxSize;
	if (responseSize > VIRTIO_GPU_STAGING_SIZE)
		return B_NO_MEMORY;
	virtio_gpu_resp_capset* response = (virtio_gpu_resp_capset*)malloc(
		responseSize);
	if (response == NULL)
		return B_NO_MEMORY;

	struct virtio_gpu_get_capset getCapset = {};
	getCapset.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET;
	getCapset.capset_id = request.cap_set_id;
	getCapset.capset_version = request.cap_set_ver;
	status = virtio_gpu_submit(info, &getCapset, sizeof(getCapset), NULL, 0,
		false, response, responseSize);
	if (status == B_OK && response->hdr.type != VIRTIO_GPU_RESP_OK_CAPSET)
		status = virtio_gpu_response_status(response->hdr);

	if (status == B_OK) {
		size_t size = min_c(request.size, capset->maxSize);
		void* target = (void*)(addr_t)request.addr;
		if (!IS_USER_ADDRESS(target))
			status = B_BAD_ADDRESS;
		else
			status = user_memcpy(target, response->capset_data, size);
	}
	free(response);
	return status;
}


static status_t
render_context_init(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_context_init request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_GPU_F_CONTEXT_INIT) == 0)
		return B_NOT_SUPPORTED;
	if (request.num_params == 0 || request.num_params > 16)
		return B_BAD_VALUE;

	virtgpu_render_context_set_param params[16];
	const void* source = (const void*)(addr_t)request.ctx_set_params;
	if (!IS_USER_ADDRESS(source)
		|| user_memcpy(params, source, request.num_params * sizeof(params[0]))
			!= B_OK) {
		return B_BAD_ADDRESS;
	}

	uint32 capsetId = 0;
	uint32 numRings = 0;
	for (uint32 i = 0; i < request.num_params; i++) {
		switch (params[i].param) {
			case VIRTGPU_CONTEXT_PARAM_CAPSET_ID:
			{
				bool found = false;
				for (uint32 j = 0; j < info->numCapsets; j++)
					found |= info->capsets[j].id == params[i].value;
				if (!found || capsetId != 0)
					return B_BAD_VALUE;
				capsetId = params[i].value;
				break;
			}
			case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
				if (params[i].value > MAX_RINGS)
					return B_BAD_VALUE;
				numRings = params[i].value;
				break;
			case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:
				// there is no event stream to read fences from
				if (params[i].value != 0)
					return B_NOT_SUPPORTED;
				break;
			case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME:
				break;
			default:
				return B_BAD_VALUE;
		}
	}

	if (client->contextCreated)
		return B_FILE_EXISTS;

	return create_context(client, capsetId, numRings);
}


static status_t
render_resource_create(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_resource_create request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0)
		return B_NOT_SUPPORTED;
	if (request.size == 0)
		request.size = B_PAGE_SIZE;

	render_bo* bo = new_bo(info, request.size, true);
	if (bo == NULL)
		return B_NO_MEMORY;

	status = ensure_context(client);

	bool created = false;
	if (status == B_OK) {
		struct virtio_gpu_resource_create_3d create = {};
		create.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
		create.resource_id = bo->handle;
		create.target = request.target;
		create.format = request.format;
		create.bind = request.bind;
		create.width = request.width;
		create.height = request.height;
		create.depth = request.depth;
		create.array_size = request.array_size;
		create.last_level = request.last_level;
		create.nr_samples = request.nr_samples;
		create.flags = request.flags;
		status = send_nodata(info, &create, sizeof(create));
		created = status == B_OK;
	}
	if (status == B_OK)
		status = attach_backing(info, bo);
	if (status == B_OK) {
		status = ctx_resource(client, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
			bo->handle, false);
	}
	if (status != B_OK) {
		if (created)
			unref_resource(info, bo->handle, true);
		delete_area(bo->kernelArea);
		free(bo);
		return status;
	}

	bo->next = client->bos;
	client->bos = bo;

	request.bo_handle = bo->handle;
	request.res_handle = bo->handle;
	status = copy_request_out(buffer, request, length);
	TRACE("resource %" B_PRIu32 ": %" B_PRIu32 "x%" B_PRIu32 ", %zu bytes\n",
		bo->handle, request.width, request.height, bo->size);
	return status;
}


static status_t
render_resource_create_blob(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_resource_create_blob request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_GPU_F_RESOURCE_BLOB) == 0)
		return B_NOT_SUPPORTED;
	if (request.size == 0
		|| (request.blob_flags & ~(VIRTGPU_BLOB_FLAG_USE_MAPPABLE
			| VIRTGPU_BLOB_FLAG_USE_SHAREABLE)) != 0) {
		return B_BAD_VALUE;
	}

	bool guestBacking;
	switch (request.blob_mem) {
		case VIRTGPU_BLOB_MEM_GUEST:
			guestBacking = true;
			break;
		case VIRTGPU_BLOB_MEM_HOST3D:
			guestBacking = false;
			break;
		case VIRTGPU_BLOB_MEM_HOST3D_GUEST:
			guestBacking = true;
			break;
		default:
			return B_BAD_VALUE;
	}
	if (request.blob_mem != VIRTGPU_BLOB_MEM_GUEST
		&& (info->features & VIRTIO_GPU_F_VIRGL) == 0) {
		return B_NOT_SUPPORTED;
	}
	bool hostMapped = request.blob_mem == VIRTGPU_BLOB_MEM_HOST3D
		&& (request.blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE) != 0;
	if (hostMapped && info->hostVisibleSize == 0)
		return B_NOT_SUPPORTED;
	if (request.cmd_size > VIRTIO_GPU_STAGING_SIZE || (request.cmd_size & 3))
		return B_BAD_VALUE;

	render_bo* bo = new_bo(info, request.size, guestBacking);
	if (bo == NULL)
		return B_NO_MEMORY;
	bo->blobMem = request.blob_mem;

	status = ensure_context(client);

	// The command that creates the host object the blob refers to. The host
	// processes it before the blob, and an error shows as the blob's.
	if (status == B_OK && request.cmd_size > 0) {
		struct virtio_gpu_cmd_submit submit = {};
		submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
		submit.hdr.ctx_id = client->contextId;
		submit.size = request.cmd_size;
		status = send_async(info, &submit, sizeof(submit),
			(const void*)(addr_t)request.cmd, request.cmd_size, true);
	}

	virtio_gpu_mem_entry* entries = NULL;
	uint32 entryCount = 0;
	if (status == B_OK && guestBacking)
		status = backing_entries(bo, &entries, &entryCount);

	bool created = false;
	if (status == B_OK) {
		struct virtio_gpu_resource_create_blob create = {};
		create.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB;
		create.hdr.ctx_id = client->contextId;
		create.resource_id = bo->handle;
		create.blob_mem = request.blob_mem;
		create.blob_flags = request.blob_flags;
		create.blob_id = request.blob_id;
		create.size = bo->size;
		create.nr_entries = entryCount;
		status = send_nodata(info, &create, sizeof(create), entries,
			entryCount * sizeof(virtio_gpu_mem_entry));
		created = status == B_OK;
	}
	free(entries);

	if (status == B_OK && hostMapped) {
		uint64 offset;
		{
			MutexLocker hostmemLocker(&info->hostmemLock);
			status = hostmem_alloc(info, bo->size, &offset);
		}
		if (status == B_OK) {
			struct virtio_gpu_resource_map_blob map = {};
			struct virtio_gpu_resp_map_info response = {};
			map.hdr.type = VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB;
			map.hdr.ctx_id = client->contextId;
			map.resource_id = bo->handle;
			map.offset = offset;
			status = virtio_gpu_submit(info, &map, sizeof(map), NULL, 0, false,
				&response, sizeof(response));
			if (status == B_OK
				&& response.hdr.type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
				ERROR("MAP_BLOB failed: %#" B_PRIx32 "\n", response.hdr.type);
				status = virtio_gpu_response_status(response.hdr);
				if (status == B_OK)
					status = B_ERROR;
			}
			if (status == B_OK) {
				bo->hostMapped = true;
				bo->hostOffset = offset;
				bo->mapInfo = response.map_info;
			} else {
				MutexLocker hostmemLocker(&info->hostmemLock);
				hostmem_free(info, offset);
			}
		}
	}

	if (status == B_OK) {
		status = ctx_resource(client, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
			bo->handle, false);
	}

	if (status != B_OK) {
		if (bo->hostMapped) {
			struct virtio_gpu_resource_unmap_blob unmap = {};
			unmap.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
			unmap.resource_id = bo->handle;
			if (send_nodata(info, &unmap, sizeof(unmap)) == B_OK) {
				MutexLocker hostmemLocker(&info->hostmemLock);
				hostmem_free(info, bo->hostOffset);
			}
		}
		if (created)
			unref_resource(info, bo->handle, true);
		if (bo->kernelArea >= 0)
			delete_area(bo->kernelArea);
		free(bo);
		return status;
	}

	bo->next = client->bos;
	client->bos = bo;

	request.bo_handle = bo->handle;
	request.res_handle = bo->handle;
	TRACE("blob %" B_PRIu32 ": mem %" B_PRIu32 ", %zu bytes%s\n", bo->handle,
		bo->blobMem, bo->size, bo->hostMapped ? ", host mapped" : "");
	return copy_request_out(buffer, request, length);
}


static status_t
render_resource_info(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_resource_info request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_bo* bo = find_bo(client, request.bo_handle);
	if (bo == NULL)
		return B_ENTRY_NOT_FOUND;

	request.res_handle = bo->handle;
	request.size = bo->size;
	request.blob_mem = bo->blobMem;
	return copy_request_out(buffer, request, length);
}


static status_t
render_map(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_map request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_bo* bo = find_bo(client, request.handle);
	if (bo == NULL)
		return B_ENTRY_NOT_FOUND;

	if (bo->teamArea < 0) {
		void* address = NULL;
		const uint32 protection = B_READ_AREA | B_WRITE_AREA | B_KERNEL_AREA;
		area_id area;
		if (bo->hostMapped) {
			uint32 memoryType;
			switch (bo->mapInfo & VIRTIO_GPU_MAP_CACHE_MASK) {
				case VIRTIO_GPU_MAP_CACHE_CACHED:
					memoryType = B_WRITE_BACK_MEMORY;
					break;
				case VIRTIO_GPU_MAP_CACHE_WC:
					memoryType = B_WRITE_COMBINING_MEMORY;
					break;
				default:
					memoryType = B_UNCACHED_MEMORY;
					break;
			}
			area = vm_map_physical_memory(client->team, "virtio_gpu blob",
				&address, B_RANDOMIZED_ANY_ADDRESS | memoryType, bo->size,
				protection | B_SHARED_AREA,
				info->hostVisibleAddress + bo->hostOffset, false);
		} else if (bo->kernelArea >= 0) {
			area = vm_clone_area(client->team, "virtio_gpu bo", &address,
				B_RANDOMIZED_ANY_ADDRESS, protection, REGION_NO_PRIVATE_MAP,
				bo->kernelArea, true);
		} else
			return B_NOT_ALLOWED;

		if (area < 0) {
			ERROR("team %" B_PRId32 ": cannot map %" B_PRIu32 ": %s\n",
				client->team, bo->handle, strerror(area));
			return area;
		}
		bo->teamArea = area;
		bo->teamAddress = address;
	}

	request.address = (addr_t)bo->teamAddress;
	request.area = bo->teamArea;
	return copy_request_out(buffer, request, length);
}


/*!	Reads the sync objects of an EXECBUFFER, \a count of them \a stride bytes
	apart.
*/
static status_t
copy_execbuffer_syncobjs(uint64 address, uint32 count, uint32 stride,
	virtgpu_render_execbuffer_syncobj* syncobjs)
{
	if (count == 0)
		return B_OK;
	if (count > MAX_FENCES || stride < sizeof(*syncobjs))
		return B_BAD_VALUE;
	const uint8* source = (const uint8*)(addr_t)address;
	for (uint32 i = 0; i < count; i++) {
		const uint8* item = source + (size_t)i * stride;
		if (!IS_USER_ADDRESS(item)
			|| user_memcpy(&syncobjs[i], item, sizeof(*syncobjs)) != B_OK) {
			return B_BAD_ADDRESS;
		}
		if (syncobjs[i].point != 0)
			return B_NOT_SUPPORTED;
	}
	return B_OK;
}


static status_t
render_execbuffer(render_client* client, void* buffer, size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_execbuffer request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0)
		return B_NOT_SUPPORTED;
	uint32 allowedFlags = VIRTGPU_EXECBUF_RING_IDX;
	if (client->version >= 2)
		allowedFlags |= VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT;
	if ((request.flags & ~allowedFlags) != 0)
		return B_NOT_SUPPORTED;
	if (client->version < 2
		&& (request.num_in_syncobjs != 0 || request.num_out_syncobjs != 0))
		return B_NOT_SUPPORTED;
	if (request.size > VIRTIO_GPU_STAGING_SIZE || (request.size & 3) != 0)
		return B_BAD_VALUE;
	if (request.num_bo_handles > MAX_BO_HANDLES)
		return B_BAD_VALUE;

	status = ensure_context(client);
	if (status != B_OK)
		return status;
	const bool ring = (request.flags & VIRTGPU_EXECBUF_RING_IDX) != 0;
	if (ring && request.ring_idx >= client->numRings)
		return B_BAD_VALUE;
	const uint32 timeline = ring ? request.ring_idx : client->numRings;

	// The buffers the commands use must be this client's; the host checks
	// that they are attached to the context.
	uint32* handles = NULL;
	if (request.num_bo_handles > 0) {
		const uint32* source = (const uint32*)(addr_t)request.bo_handles;
		handles = (uint32*)malloc(request.num_bo_handles * sizeof(uint32));
		if (handles == NULL)
			return B_NO_MEMORY;
		if (!IS_USER_ADDRESS(source)
			|| user_memcpy(handles, source,
				request.num_bo_handles * sizeof(uint32)) != B_OK) {
			free(handles);
			return B_BAD_ADDRESS;
		}
		for (uint32 i = 0; i < request.num_bo_handles; i++) {
			if (find_bo(client, handles[i]) == NULL) {
				free(handles);
				return B_ENTRY_NOT_FOUND;
			}
		}
	}
	MemoryDeleter handlesDeleter(handles);

	// on the heap: kernel stacks are small
	virtgpu_render_execbuffer_syncobj* inSyncobjs = NULL;
	virtgpu_render_execbuffer_syncobj* outSyncobjs = NULL;
	render_fence* waits = NULL;
	const uint32 syncobjCount = request.num_in_syncobjs
		+ request.num_out_syncobjs;
	if (syncobjCount > 0 || (request.flags & VIRTGPU_EXECBUF_FENCE_FD_IN) != 0) {
		if (request.num_in_syncobjs > MAX_FENCES
			|| request.num_out_syncobjs > MAX_FENCES) {
			return B_BAD_VALUE;
		}
		inSyncobjs = (virtgpu_render_execbuffer_syncobj*)malloc(
			(syncobjCount + 1) * sizeof(virtgpu_render_execbuffer_syncobj)
			+ (request.num_in_syncobjs + 1) * sizeof(render_fence));
		if (inSyncobjs == NULL)
			return B_NO_MEMORY;
		outSyncobjs = inSyncobjs + request.num_in_syncobjs;
		waits = (render_fence*)(inSyncobjs + syncobjCount + 1);
	}
	MemoryDeleter syncobjsDeleter(inSyncobjs);
	status = copy_execbuffer_syncobjs(request.in_syncobjs,
		request.num_in_syncobjs, request.syncobj_stride, inSyncobjs);
	if (status == B_OK) {
		status = copy_execbuffer_syncobjs(request.out_syncobjs,
			request.num_out_syncobjs, request.syncobj_stride, outSyncobjs);
	}
	if (status != B_OK)
		return status;
	for (uint32 i = 0; i < request.num_out_syncobjs; i++) {
		if (find_syncobj(client, outSyncobjs[i].handle) == NULL)
			return B_BAD_VALUE;
	}

	// In-fences of this ring are ordered before this submission anyway;
	// others must have signalled before it is queued.
	uint32 waitCount = 0;
	for (uint32 i = 0; i <= request.num_in_syncobjs; i++) {
		uint32 handle;
		if (i < request.num_in_syncobjs)
			handle = inSyncobjs[i].handle;
		else if ((request.flags & VIRTGPU_EXECBUF_FENCE_FD_IN) != 0)
			handle = request.fence_fd;
		else
			break;
		render_syncobj* syncobj = find_syncobj(client, handle);
		if (syncobj == NULL || !syncobj->hasFence)
			return B_BAD_VALUE;
		if (syncobj->fence.timeline != timeline
			&& !fence_signalled(client, syncobj->fence)) {
			waits[waitCount++] = syncobj->fence;
		}
	}
	if (waitCount > 0) {
		mutex_unlock(&client->lock);
		status = wait_fences(client, waits, waitCount, true,
			B_INFINITE_TIMEOUT);
		mutex_lock(&client->lock);
		if (status != B_OK)
			return status;
	}

	render_fence fence = { timeline, client->timelines[timeline].submitted };
	if (request.size > 0) {
		virtio_gpu_timeline* line = &client->timelines[timeline];
		fence.seqno = ++line->submitted;

		struct virtio_gpu_cmd_submit submit = {};
		submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
		submit.hdr.ctx_id = client->contextId;
		if (ring) {
			submit.hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
			submit.hdr.ring_idx = request.ring_idx;
		}
		submit.size = request.size;
		status = virtio_gpu_submit(info, &submit, sizeof(submit),
			(const void*)(addr_t)request.command, request.size, true, NULL, 0,
			line, fence.seqno);
		if (status != B_OK) {
			line->submitted--;
			return status;
		}
	}
	// with nothing to run, the fence is that of the last submission

	for (uint32 i = 0; i < request.num_bo_handles; i++)
		find_bo(client, handles[i])->fence = fence;

	for (uint32 i = 0; i < request.num_in_syncobjs; i++) {
		if ((inSyncobjs[i].flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET) != 0) {
			render_syncobj* syncobj = find_syncobj(client,
				inSyncobjs[i].handle);
			if (syncobj != NULL)
				syncobj->hasFence = false;
		}
	}
	for (uint32 i = 0; i < request.num_out_syncobjs; i++) {
		render_syncobj* syncobj = find_syncobj(client, outSyncobjs[i].handle);
		syncobj->hasFence = true;
		syncobj->fence = fence;
	}

	if ((request.flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) != 0) {
		uint32 handle;
		render_syncobj* syncobj;
		status = new_syncobj(client, &handle, &syncobj);
		if (status != B_OK)
			return status;
		syncobj->hasFence = true;
		syncobj->fence = fence;
		request.fence_fd = handle;
		status = copy_request_out(buffer, request, length);
	}

	// for waiters on sync objects that had no fence yet
	if (request.num_out_syncobjs > 0)
		info->fenceCondition.NotifyAll();
	return status;
}


static status_t
render_transfer(render_client* client, uint32 type, void* buffer,
	size_t length)
{
	virtio_gpu_driver_info* info = client->info;
	virtgpu_render_transfer request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_bo* bo = find_bo(client, request.bo_handle);
	if (bo == NULL)
		return B_ENTRY_NOT_FOUND;
	if (bo->kernelArea < 0)
		return B_BAD_VALUE;

	struct virtio_gpu_transfer_host_3d transfer = {};
	transfer.hdr.type = type;
	transfer.hdr.ctx_id = client->contextId;
	transfer.box.x = request.box.x;
	transfer.box.y = request.box.y;
	transfer.box.z = request.box.z;
	transfer.box.w = request.box.w;
	transfer.box.h = request.box.h;
	transfer.box.d = request.box.d;
	transfer.offset = request.offset;
	transfer.resource_id = bo->handle;
	transfer.level = request.level;
	transfer.stride = request.stride;
	transfer.layer_stride = request.layer_stride;

	status = ensure_context(client);
	if (status != B_OK)
		return status;
	// The host carries the transfer out when it processes it, after the
	// commands before it: once answered, the data is where it should be.
	return send_nodata(info, &transfer, sizeof(transfer));
}


static status_t
render_wait(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_wait request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_bo* bo = find_bo(client, request.handle);
	if (bo == NULL)
		return B_ENTRY_NOT_FOUND;
	if (fence_signalled(client, bo->fence))
		return B_OK;
	if ((request.flags & VIRTGPU_WAIT_NOWAIT) != 0)
		return B_BUSY;

	render_fence fence = bo->fence;
	mutex_unlock(&client->lock);
	status = wait_fence(client, fence);
	mutex_lock(&client->lock);
	return status;
}


static status_t
render_present(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_present request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	virtio_gpu_driver_info* info = client->info;
	MutexLocker open(&info->openLock);
	if (info->openCount == 0 || atomic_get(&info->displayTeam) != client->team)
		return B_NOT_ALLOWED;
	MutexLocker command(&info->commandLock);
	if (request.handle == 0)
		return virtio_gpu_present(info, 0, 0, false);

	render_bo* bo = find_bo(client, request.handle);
	sem_info sem;
	if (bo == NULL || bo->original != NULL || request.width != info->displayWidth
		|| request.height != info->displayHeight || request.stride < request.width * 4
		|| (uint64)request.stride * request.height > bo->size
		|| get_sem_info(request.ready, &sem) != B_OK || sem.team != client->team) {
		return B_BAD_VALUE;
	}

	status = watch_fence(client, bo, bo->fence, request.ready);
	if (status != B_OK)
		return status;
	bo->presented = true;
	return virtio_gpu_present(info, bo->handle, request.stride, bo->blobMem != 0);
}


static status_t
render_share(render_client* client, void* buffer, size_t length, uint32 op)
{
	virtgpu_render_share request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	if (op != VIRTGPU_RENDER_IMPORT) {
		render_bo* bo = find_bo(client, request.handle);
		if (bo == NULL || bo->original != NULL)
			return B_BAD_VALUE;

		MutexLocker locker(&sGrantLock);
		if (request.team < 0) {
			revoke_grant(bo);
			return B_OK;
		}
		bool async = op == VIRTGPU_RENDER_SHARE_ASYNC;
		render_fence fence = bo->fence;
		if (request.acquire != 0) {
			render_syncobj* acquire = find_syncobj(client, request.acquire);
			if (acquire == NULL)
				return B_BAD_VALUE;
			if (!acquire->hasFence || (!async && !fence_signalled(client, acquire->fence)))
				return B_BUSY;
			fence = acquire->fence;
		}
		// A compositor can keep its imported handle until the next swap.
		// It must still consume a fresh grant for each use.
		if (bo->owner != NULL || (!async && !fence_signalled(client, bo->fence))
			|| (atomic_get(&bo->references) != 1
				&& (!async || bo->recipient != request.team))) {
			return B_BUSY;
		}
		bo->asyncGrant = async;
		bo->acquire = fence;
		bo->owner = client;
		bo->recipient = request.team;
		bo->nextGrant = sGrants;
		sGrants = bo;
		return B_OK;
	}

	render_bo* previous = find_bo(client, request.handle);
	status = ensure_context(client);
	if (status != B_OK)
		return status;

	render_bo* imported = (render_bo*)calloc(1, sizeof(render_bo));
	if (imported == NULL)
		return B_NO_MEMORY;
	MemoryDeleter deleter(imported);
	{
		MutexLocker locker(&sGrantLock);
		render_bo* bo = sGrants;
		while (bo != NULL && (bo->owner->info != client->info
				|| bo->handle != request.handle)) {
			bo = bo->nextGrant;
		}
		if (bo == NULL || bo->owner->team != request.team
			|| bo->recipient != client->team || bo->owner->capset != client->capset)
			return B_NOT_ALLOWED;

		if (previous != NULL && (!bo->asyncGrant || previous->original != bo))
			return B_NAME_IN_USE;
		if (bo->asyncGrant) {
			sem_info sem;
			if (get_sem_info(request.ready, &sem) != B_OK || sem.team != client->team)
				return B_BAD_VALUE;
			status = watch_fence(bo->owner, bo, bo->acquire, request.ready);
			if (status != B_OK)
				return status;
		}
		revoke_grant(bo);
		if (previous != NULL)
			return B_OK;
		atomic_add(&bo->references, 1);
		imported->original = bo;
		imported->size = bo->size;
		imported->handle = bo->handle;
		imported->blobMem = bo->blobMem;
		imported->kernelArea = -1;
		imported->teamArea = -1;
	}
	status = ctx_resource(client, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
		imported->handle, true);
	if (status != B_OK) {
		// Drop the pin without detaching a resource that never attached.
		release_backing(client->info, imported->original);
		return status;
	}
	imported->next = client->bos;
	client->bos = imported;
	deleter.Detach();
	return B_OK;
}


static status_t
render_close_handle(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_close_handle request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_bo** link = &client->bos;
	while (*link != NULL && (*link)->handle != request.handle)
		link = &(*link)->next;
	if (*link == NULL)
		return B_ENTRY_NOT_FOUND;

	render_bo* bo = *link;
	*link = bo->next;
	destroy_bo(client, bo);
	return B_OK;
}


//	#pragma mark - sync object requests


static status_t
render_syncobj_create(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_syncobj_create request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if ((request.flags & ~VIRTGPU_SYNCOBJ_CREATE_SIGNALED) != 0)
		return B_BAD_VALUE;

	render_syncobj* syncobj;
	status = new_syncobj(client, &request.handle, &syncobj);
	if (status != B_OK)
		return status;
	if ((request.flags & VIRTGPU_SYNCOBJ_CREATE_SIGNALED) != 0) {
		syncobj->hasFence = true;
		syncobj->fence.seqno = 0;
	}
	return copy_request_out(buffer, request, length);
}


static status_t
render_syncobj_destroy(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_syncobj_create request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	render_syncobj* syncobj = find_syncobj(client, request.handle);
	if (syncobj == NULL)
		return B_BAD_VALUE;
	client->syncobjs[request.handle - 1] = NULL;
	free(syncobj);
	return B_OK;
}


static status_t
render_syncobj_wait(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_syncobj_wait request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if ((request.flags & ~(VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_ALL
			| VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT
			| VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)) != 0) {
		return B_BAD_VALUE;
	}

	uint32 handles[MAX_FENCES];
	virtgpu_render_syncobj_array array = { request.handles,
		request.count_handles, 0 };
	status = copy_handles_in(array, handles);
	if (status != B_OK)
		return status;

	const bool all = (request.flags & VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	const bool forSubmit
		= (request.flags & VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0;
	const bool available
		= (request.flags & VIRTGPU_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
	bigtime_t timeout = request.timeout_nsec <= 0 ? 0
		: request.timeout_nsec / 1000 >= B_INFINITE_TIMEOUT / 2
			? B_INFINITE_TIMEOUT : request.timeout_nsec / 1000;

	virtio_gpu_driver_info* info = client->info;
	render_fence* fences = (render_fence*)malloc(
		request.count_handles * sizeof(render_fence));
	if (fences == NULL)
		return B_NO_MEMORY;
	MemoryDeleter fencesDeleter(fences);

	uint32 first = 0;
	while (true) {
		// Sync objects without a fence get one from a submission on another
		// thread, which notifies the fenceCondition: look again then.
		ConditionVariableEntry entry;
		info->fenceCondition.Add(&entry);

		uint32 missing = 0;
		for (uint32 i = 0; i < request.count_handles; i++) {
			render_syncobj* syncobj = find_syncobj(client, handles[i]);
			if (syncobj == NULL)
				return B_BAD_VALUE;
			if (!syncobj->hasFence) {
				if (!forSubmit)
					return B_BAD_VALUE;
				missing++;
				fences[i].timeline = 0;
				fences[i].seqno = FENCE_NEVER;
			} else {
				fences[i] = syncobj->fence;
				if (available)
					fences[i].seqno = 0;
			}
		}

		if (missing == 0) {
			// every fence is known: wait for them
			mutex_unlock(&client->lock);
			status = wait_fences(client, fences, request.count_handles, all,
				timeout, &first);
			mutex_lock(&client->lock);
			break;
		}

		status = wait_fences(client, fences, request.count_handles, all, 0,
			&first);
		if (status == B_OK)
			break;
		if (timeout != B_INFINITE_TIMEOUT && system_time() >= timeout)
			return B_TIMED_OUT;
		mutex_unlock(&client->lock);
		status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, timeout);
		mutex_lock(&client->lock);
		if (status == B_INTERRUPTED)
			return status;
	}
	if (status != B_OK)
		return status;

	request.first_signaled = first;
	return copy_request_out(buffer, request, length);
}


static status_t
render_syncobj_reset_signal(render_client* client, void* buffer, size_t length,
	bool signal)
{
	virtgpu_render_syncobj_array request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	uint32 handles[MAX_FENCES];
	status = copy_handles_in(request, handles);
	if (status != B_OK)
		return status;
	for (uint32 i = 0; i < request.count_handles; i++) {
		if (find_syncobj(client, handles[i]) == NULL)
			return B_BAD_VALUE;
	}
	for (uint32 i = 0; i < request.count_handles; i++) {
		render_syncobj* syncobj = find_syncobj(client, handles[i]);
		syncobj->hasFence = signal;
		syncobj->fence.seqno = 0;
	}
	if (signal)
		client->info->fenceCondition.NotifyAll();
	return B_OK;
}


static status_t
render_syncobj_transfer(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_syncobj_transfer request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;
	if (request.src_point != 0 || request.dst_point != 0)
		return B_NOT_SUPPORTED;

	render_syncobj* source = find_syncobj(client, request.src_handle);
	render_syncobj* target = find_syncobj(client, request.dst_handle);
	if (source == NULL || target == NULL)
		return B_BAD_VALUE;
	if (!source->hasFence)
		return B_BAD_VALUE;
	*target = *source;
	client->info->fenceCondition.NotifyAll();
	return B_OK;
}


static status_t
render_syncobj_query(render_client* client, void* buffer, size_t length)
{
	virtgpu_render_syncobj_query request;
	status_t status = copy_request_in(request, buffer, length);
	if (status != B_OK)
		return status;

	uint32 handles[MAX_FENCES];
	virtgpu_render_syncobj_array array = { request.handles,
		request.count_handles, 0 };
	status = copy_handles_in(array, handles);
	if (status != B_OK)
		return status;

	uint64* points = (uint64*)calloc(request.count_handles, sizeof(uint64));
	if (points == NULL)
		return B_NO_MEMORY;
	MemoryDeleter pointsDeleter(points);
	for (uint32 i = 0; i < request.count_handles; i++) {
		if (find_syncobj(client, handles[i]) == NULL)
			return B_BAD_VALUE;
		// binary sync objects have no points, as on Linux
	}
	void* target = (void*)(addr_t)request.points;
	if (!IS_USER_ADDRESS(target))
		return B_BAD_ADDRESS;
	return user_memcpy(target, points, request.count_handles * sizeof(uint64));
}


//	#pragma mark - device module


static status_t
render_init_device(void* _info, void** _cookie)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;
	status_t status = virtio_gpu_acquire_hw(info);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0) {
		virtio_gpu_release_hw(info);
		return B_NOT_SUPPORTED;
	}

	*_cookie = info;
	return B_OK;
}


static void
render_uninit_device(void* cookie)
{
	virtio_gpu_release_hw((virtio_gpu_driver_info*)cookie);
}


static status_t
render_open(void* _info, const char* path, int openMode, void** _cookie)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;

	render_client* client = (render_client*)calloc(1, sizeof(render_client));
	if (client == NULL)
		return B_NO_MEMORY;

	virtio_gpu_read_test_settings(info);

	client->info = info;
	client->team = team_get_current_team_id();
	client->contextId = atomic_add(&info->nextContextId, 1);
	client->version = 1;
	mutex_init(&client->lock, "virtio_gpu render client");

	TRACE("team %" B_PRId32 " opened context %" B_PRIu32 "\n", client->team,
		client->contextId);
	*_cookie = client;
	return B_OK;
}


static status_t
render_close(void* cookie)
{
	return B_OK;
}


static status_t
render_free(void* cookie)
{
	render_client* client = (render_client*)cookie;
	virtio_gpu_driver_info* info = client->info;

	mutex_lock(&client->lock);
	// the requests in flight point to the timelines
	drain_timelines(client);

	while (client->bos != NULL) {
		render_bo* bo = client->bos;
		client->bos = bo->next;
		destroy_bo(client, bo);
	}

	if (client->contextCreated) {
		struct virtio_gpu_ctx_destroy request = {};
		request.hdr.type = VIRTIO_GPU_CMD_CTX_DESTROY;
		request.hdr.ctx_id = client->contextId;
		send_nodata(info, &request, sizeof(request));
	}

	for (uint32 i = 0; i < client->syncobjSlots; i++)
		free(client->syncobjs[i]);
	free(client->syncobjs);
	free(client->timelines);

	mutex_destroy(&client->lock);
	free(client);
	return B_OK;
}


static status_t
render_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
render_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
render_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	render_client* client = (render_client*)cookie;

	if (team_get_current_team_id() != client->team)
		return B_NOT_ALLOWED;

	// Requests that wait release the lock meanwhile; the client stays.
	MutexLocker locker(&client->lock);

	// sync objects only for clients that know them
	if (op >= VIRTGPU_RENDER_SYNCOBJ_CREATE && client->version < 2)
		return B_DEV_INVALID_IOCTL;

	switch (op) {
		// fcntl(F_SETFL) on the node, as a Linux DRM file takes O_NONBLOCK:
		// nothing here reads or blocks on it
		case B_SET_NONBLOCKING_IO:
		case B_SET_BLOCKING_IO:
			return B_OK;

		case VIRTGPU_RENDER_GET_VERSION:
		{
			virtgpu_render_version version;
			status_t status = copy_request_in(version, buffer, length);
			if (status != B_OK)
				return status;
			client->version = max_c(1u, min_c(version.client_version,
				(uint32)VIRTGPU_RENDER_IOCTL_VERSION));
			version.version = client->version;
			return copy_request_out(buffer, version, length);
		}
		case VIRTGPU_RENDER_GETPARAM:
			return render_getparam(client, buffer, length);
		case VIRTGPU_RENDER_GET_CAPS:
			return render_get_caps(client, buffer, length);
		case VIRTGPU_RENDER_CONTEXT_INIT:
			return render_context_init(client, buffer, length);
		case VIRTGPU_RENDER_RESOURCE_CREATE:
			return render_resource_create(client, buffer, length);
		case VIRTGPU_RENDER_RESOURCE_CREATE_BLOB:
			return render_resource_create_blob(client, buffer, length);
		case VIRTGPU_RENDER_RESOURCE_INFO:
			return render_resource_info(client, buffer, length);
		case VIRTGPU_RENDER_MAP:
			return render_map(client, buffer, length);
		case VIRTGPU_RENDER_EXECBUFFER:
			return render_execbuffer(client, buffer, length);
		case VIRTGPU_RENDER_TRANSFER_TO_HOST:
			return render_transfer(client, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
				buffer, length);
		case VIRTGPU_RENDER_TRANSFER_FROM_HOST:
			return render_transfer(client,
				VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, buffer, length);
		case VIRTGPU_RENDER_WAIT:
			return render_wait(client, buffer, length);
		case VIRTGPU_RENDER_PRESENT:
			return render_present(client, buffer, length);
		case VIRTGPU_RENDER_SHARE_ASYNC:
		case VIRTGPU_RENDER_SHARE:
		case VIRTGPU_RENDER_IMPORT:
			return render_share(client, buffer, length, op);
		case VIRTGPU_RENDER_CLOSE_HANDLE:
			return render_close_handle(client, buffer, length);
		case VIRTGPU_RENDER_SYNCOBJ_CREATE:
			return render_syncobj_create(client, buffer, length);
		case VIRTGPU_RENDER_SYNCOBJ_DESTROY:
			return render_syncobj_destroy(client, buffer, length);
		case VIRTGPU_RENDER_SYNCOBJ_WAIT:
			return render_syncobj_wait(client, buffer, length);
		case VIRTGPU_RENDER_SYNCOBJ_RESET:
			return render_syncobj_reset_signal(client, buffer, length, false);
		case VIRTGPU_RENDER_SYNCOBJ_SIGNAL:
			return render_syncobj_reset_signal(client, buffer, length, true);
		case VIRTGPU_RENDER_SYNCOBJ_TRANSFER:
			return render_syncobj_transfer(client, buffer, length);
		case VIRTGPU_RENDER_SYNCOBJ_QUERY:
			return render_syncobj_query(client, buffer, length);
	}

	return B_DEV_INVALID_IOCTL;
}


struct device_module_info gVirtioGpuRender = {
	{
		VIRTIO_GPU_RENDER_MODULE_NAME,
		0,
		NULL
	},

	render_init_device,
	render_uninit_device,
	NULL,	// remove

	render_open,
	render_close,
	render_free,
	render_read,
	render_write,
	NULL,	// io
	render_ioctl,

	NULL,	// select
	NULL,	// deselect
};

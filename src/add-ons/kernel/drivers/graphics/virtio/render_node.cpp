/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */


// The render node, /dev/gpu/virtio_gpu/<n>: one 3D context per open file,
// driven through the requests in <virtgpu_render.h>, which mirror the Linux
// virtio-gpu DRM ioctls.
//
// Commands go to the host one at a time (the device's commandLock), and the
// host processes them in order: a 3D transfer from the host comes after the
// rendering submitted before it, and its data is in the guest pages once the
// command is answered. Only host-visible blobs, which the CPU reads directly,
// need to wait for the host GPU: VIRTGPU_RENDER_WAIT on one sends a fenced
// empty submission if the context submitted work since its last fence (a
// fence costs up to 20 ms with QEMU, which polls them).
//
// Buffers belong to the team that opened the file: requests from any other
// team (a fork()ed child, say) are refused, and their CPU mappings are areas
// the kernel creates in that team and deletes when the handle is closed.


#include <new>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define MAX_BO_HANDLES	65536


struct render_bo {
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
};


struct render_client {
	virtio_gpu_driver_info*	info;
	team_id			team;
	mutex			lock;

	uint32			contextId;		// 0 until created
	bool			contextCreated;
	uint32			numRings;
	bool			unfencedWork;	// submitted since the last fence

	render_bo*		bos;
};


//	#pragma mark - host-visible memory


/*!	First fit in the host-visible region, page aligned. Called with the
	commandLock held.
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


//	#pragma mark - host commands (commandLock held)


static status_t
send_nodata(virtio_gpu_driver_info* info, void* cmd, size_t size,
	size_t extraSize = 0, bool fence = false)
{
	virtio_gpu_ctrl_hdr response = {};
	status_t status = virtio_gpu_send_cmd_ex(info, cmd, size, &response,
		sizeof(response), extraSize, fence);
	if (status != B_OK)
		return status;
	status = virtio_gpu_response_status(response);
	if (status != B_OK) {
		ERROR("command %#" B_PRIx32 " failed: %#" B_PRIx32 "\n",
			((virtio_gpu_ctrl_hdr*)cmd)->type, response.type);
	}
	return status;
}


static status_t
create_context(render_client* client, uint32 capsetId)
{
	virtio_gpu_driver_info* info = client->info;

	struct virtio_gpu_ctx_create request = {};
	request.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
	request.hdr.ctx_id = client->contextId;
	if ((info->features & VIRTIO_GPU_F_CONTEXT_INIT) != 0)
		request.context_init = capsetId & VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK;
	int length = snprintf(request.debug_name, sizeof(request.debug_name),
		"team %" B_PRId32, client->team);
	request.nlen = length;

	status_t status = send_nodata(info, &request, sizeof(request));
	if (status == B_OK)
		client->contextCreated = true;
	return status;
}


/*!	Linux creates a client's context on its first use, if it did not ask for
	a particular one with CONTEXT_INIT; so does this. Called with the client's
	lock and the commandLock held.
*/
static status_t
ensure_context(render_client* client)
{
	if (client->contextCreated)
		return B_OK;
	return create_context(client, 0);
}


static status_t
ctx_resource(render_client* client, uint32 type, uint32 resourceId)
{
	struct virtio_gpu_ctx_resource request = {};
	request.hdr.type = type;
	request.hdr.ctx_id = client->contextId;
	request.resource_id = resourceId;
	return send_nodata(client->info, &request, sizeof(request));
}


/*!	Writes the guest backing's memory entries into the staging buffer and
	returns their number.
*/
static status_t
stage_backing_entries(virtio_gpu_driver_info* info, render_bo* bo,
	uint32* _count)
{
	void* address = NULL;
	area_info areaInfo;
	status_t status = get_area_info(bo->kernelArea, &areaInfo);
	if (status != B_OK)
		return status;
	address = areaInfo.address;

	virtio_gpu_mem_entry* entries = (virtio_gpu_mem_entry*)info->stagingBuffer;
	const uint32 maxEntries = VIRTIO_GPU_STAGING_SIZE / sizeof(*entries);
	uint32 count = 0;

	size_t offset = 0;
	while (offset < bo->size) {
		physical_entry runs[32];
		uint32 runCount = 32;
		status = get_memory_map_etc(B_SYSTEM_TEAM, (uint8*)address + offset,
			bo->size - offset, runs, &runCount);
		if (status != B_OK && status != B_BUFFER_OVERFLOW)
			return status;
		if (runCount == 0)
			return B_ERROR;

		for (uint32 i = 0; i < runCount; i++) {
			if (count > 0 && entries[count - 1].addr + entries[count - 1].length
					== runs[i].address) {
				entries[count - 1].length += runs[i].size;
			} else {
				if (count == maxEntries)
					return B_NO_MEMORY;
				entries[count].addr = runs[i].address;
				entries[count].length = runs[i].size;
				entries[count].padding = 0;
				count++;
			}
			offset += runs[i].size;
		}
	}

	*_count = count;
	return B_OK;
}


static status_t
attach_backing(virtio_gpu_driver_info* info, render_bo* bo)
{
	uint32 count;
	status_t status = stage_backing_entries(info, bo, &count);
	if (status != B_OK)
		return status;

	struct virtio_gpu_resource_attach_backing request = {};
	request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
	request.resource_id = bo->handle;
	request.nr_entries = count;
	return send_nodata(info, &request, sizeof(request),
		count * sizeof(virtio_gpu_mem_entry));
}


static status_t
unref_resource(virtio_gpu_driver_info* info, uint32 resourceId)
{
	struct virtio_gpu_resource_unref request = {};
	request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
	request.resource_id = resourceId;
	return send_nodata(info, &request, sizeof(request));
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


/*!	Releases everything a buffer holds, on the host as well. The buffer must
	not be in the client's list any more. Called with the client's lock held.
*/
static void
destroy_bo(render_client* client, render_bo* bo)
{
	virtio_gpu_driver_info* info = client->info;

	if (bo->teamArea >= 0)
		vm_delete_area(client->team, bo->teamArea, true);

	{
		MutexLocker commandLocker(&info->commandLock);
		if (client->contextCreated)
			ctx_resource(client, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, bo->handle);
		if (bo->hostMapped) {
			struct virtio_gpu_resource_unmap_blob request = {};
			request.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
			request.resource_id = bo->handle;
			if (send_nodata(info, &request, sizeof(request)) == B_OK)
				hostmem_free(info, bo->hostOffset);
			// otherwise the host may still have memory there: leak the range
		}
		unref_resource(info, bo->handle);
	}

	// the host detached the backing with the resource
	if (bo->kernelArea >= 0)
		delete_area(bo->kernelArea);
	free(bo);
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
	if (responseSize > VIRTIO_GPU_COMMAND_AREA_SIZE / 2)
		return B_NO_MEMORY;
	virtio_gpu_resp_capset* response = (virtio_gpu_resp_capset*)malloc(
		responseSize);
	if (response == NULL)
		return B_NO_MEMORY;

	struct virtio_gpu_get_capset getCapset = {};
	getCapset.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET;
	getCapset.capset_id = request.cap_set_id;
	getCapset.capset_version = request.cap_set_ver;
	{
		MutexLocker commandLocker(&info->commandLock);
		status = virtio_gpu_send_cmd_ex(info, &getCapset, sizeof(getCapset),
			response, responseSize, 0, false);
	}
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
				if (params[i].value > 64)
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

	MutexLocker commandLocker(&info->commandLock);
	status = create_context(client, capsetId);
	if (status == B_OK)
		client->numRings = numRings;
	return status;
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

	{
		MutexLocker commandLocker(&info->commandLock);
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
				bo->handle);
		}
		if (status != B_OK && created)
			unref_resource(info, bo->handle);
	}
	if (status != B_OK) {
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

	MutexLocker commandLocker(&info->commandLock);
	status = ensure_context(client);

	// the command that creates the host object the blob refers to
	if (status == B_OK && request.cmd_size > 0) {
		const void* source = (const void*)(addr_t)request.cmd;
		if (!IS_USER_ADDRESS(source)
			|| user_memcpy((void*)info->stagingBuffer, source,
				request.cmd_size) != B_OK) {
			status = B_BAD_ADDRESS;
		} else {
			struct virtio_gpu_cmd_submit submit = {};
			submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
			submit.hdr.ctx_id = client->contextId;
			submit.size = request.cmd_size;
			status = send_nodata(info, &submit, sizeof(submit),
				request.cmd_size);
		}
	}

	uint32 entryCount = 0;
	if (status == B_OK && guestBacking)
		status = stage_backing_entries(info, bo, &entryCount);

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
		status = send_nodata(info, &create, sizeof(create),
			entryCount * sizeof(virtio_gpu_mem_entry));
		created = status == B_OK;
	}

	if (status == B_OK && hostMapped) {
		uint64 offset;
		status = hostmem_alloc(info, bo->size, &offset);
		if (status == B_OK) {
			struct virtio_gpu_resource_map_blob map = {};
			struct virtio_gpu_resp_map_info response = {};
			map.hdr.type = VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB;
			map.hdr.ctx_id = client->contextId;
			map.resource_id = bo->handle;
			map.offset = offset;
			status = virtio_gpu_send_cmd_ex(info, &map, sizeof(map),
				&response, sizeof(response), 0, false);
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
			} else
				hostmem_free(info, offset);
		}
	}

	if (status == B_OK) {
		status = ctx_resource(client, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
			bo->handle);
	}

	if (status != B_OK) {
		if (bo->hostMapped) {
			struct virtio_gpu_resource_unmap_blob unmap = {};
			unmap.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB;
			unmap.resource_id = bo->handle;
			if (send_nodata(info, &unmap, sizeof(unmap)) == B_OK)
				hostmem_free(info, bo->hostOffset);
		}
		if (created)
			unref_resource(info, bo->handle);
		commandLocker.Unlock();
		if (bo->kernelArea >= 0)
			delete_area(bo->kernelArea);
		free(bo);
		return status;
	}
	commandLocker.Unlock();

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
	if ((request.flags & ~VIRTGPU_EXECBUF_RING_IDX) != 0
		|| request.num_in_syncobjs != 0 || request.num_out_syncobjs != 0) {
		return B_NOT_SUPPORTED;
	}
	if ((request.flags & VIRTGPU_EXECBUF_RING_IDX) != 0
		&& request.ring_idx >= client->numRings) {
		return B_BAD_VALUE;
	}
	if (request.size == 0)
		return B_OK;
	if (request.size > VIRTIO_GPU_STAGING_SIZE || (request.size & 3) != 0)
		return B_BAD_VALUE;
	if (request.num_bo_handles > MAX_BO_HANDLES)
		return B_BAD_VALUE;

	// The buffers the commands use must be this client's; the host checks
	// that they are attached to the context.
	if (request.num_bo_handles > 0) {
		const uint32* source = (const uint32*)(addr_t)request.bo_handles;
		if (!IS_USER_ADDRESS(source))
			return B_BAD_ADDRESS;
		uint32 handles[64];
		for (uint32 done = 0; done < request.num_bo_handles;) {
			uint32 count = min_c(request.num_bo_handles - done, 64u);
			if (user_memcpy(handles, source + done, count * sizeof(uint32))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			for (uint32 i = 0; i < count; i++) {
				if (find_bo(client, handles[i]) == NULL)
					return B_ENTRY_NOT_FOUND;
			}
			done += count;
		}
	}

	const void* source = (const void*)(addr_t)request.command;
	if (!IS_USER_ADDRESS(source))
		return B_BAD_ADDRESS;

	MutexLocker commandLocker(&info->commandLock);
	status = ensure_context(client);
	if (status != B_OK)
		return status;
	if (user_memcpy((void*)info->stagingBuffer, source, request.size) != B_OK)
		return B_BAD_ADDRESS;

	struct virtio_gpu_cmd_submit submit = {};
	submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
	submit.hdr.ctx_id = client->contextId;
	if ((request.flags & VIRTGPU_EXECBUF_RING_IDX) != 0) {
		submit.hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
		submit.hdr.ring_idx = request.ring_idx;
	}
	submit.size = request.size;
	status = send_nodata(info, &submit, sizeof(submit), request.size, false);
	if (status == B_OK)
		client->unfencedWork = true;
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

	MutexLocker commandLocker(&info->commandLock);
	status = ensure_context(client);
	if (status != B_OK)
		return status;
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
	if (!bo->hostMapped || !client->unfencedWork)
		return B_OK;
	if ((request.flags & VIRTGPU_WAIT_NOWAIT) != 0)
		return B_BUSY;

	virtio_gpu_driver_info* info = client->info;
	MutexLocker commandLocker(&info->commandLock);
	struct virtio_gpu_cmd_submit submit = {};
	submit.hdr.type = VIRTIO_GPU_CMD_SUBMIT_3D;
	submit.hdr.ctx_id = client->contextId;
	status = send_nodata(info, &submit, sizeof(submit), 0, true);
	if (status == B_OK)
		client->unfencedWork = false;
	return status;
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

	client->info = info;
	client->team = team_get_current_team_id();
	client->contextId = atomic_add(&info->nextContextId, 1);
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
	while (client->bos != NULL) {
		render_bo* bo = client->bos;
		client->bos = bo->next;
		destroy_bo(client, bo);
	}

	if (client->contextCreated) {
		MutexLocker commandLocker(&info->commandLock);
		struct virtio_gpu_ctx_destroy request = {};
		request.hdr.type = VIRTIO_GPU_CMD_CTX_DESTROY;
		request.hdr.ctx_id = client->contextId;
		send_nodata(info, &request, sizeof(request));
	}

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

	MutexLocker locker(&client->lock);

	switch (op) {
		case VIRTGPU_RENDER_GET_VERSION:
		{
			virtgpu_render_version version = {};
			version.version = VIRTGPU_RENDER_IOCTL_VERSION;
			if (buffer == NULL || !IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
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
		case VIRTGPU_RENDER_CLOSE_HANDLE:
			return render_close_handle(client, buffer, length);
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

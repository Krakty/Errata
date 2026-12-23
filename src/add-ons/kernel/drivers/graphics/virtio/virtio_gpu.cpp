/*
 * Copyright 2023, Jérôme Duval, jerome.duval@gmail.com.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stddef.h>

#include <driver_settings.h>
#include <graphic_driver.h>

#include <lock.h>
#include <virtio.h>
#include <virtio_info.h>

#include <util/AutoLock.h>

#include "virtio_gpu.h"
#include "virtio_gpu_damage.h"


#define VIRTIO_GPU_DRIVER_MODULE_NAME "drivers/graphics/virtio_gpu/driver_v1"
#define VIRTIO_GPU_DEVICE_ID_GENERATOR	"virtio_gpu/device_id"




#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <fs/devfs.h>
#include <kernel.h>

#define ROUND_TO_PAGE_SIZE(x) (((x) + (B_PAGE_SIZE) - 1) & ~((B_PAGE_SIZE) - 1))


#define DEVICE_NAME				"virtio_gpu"
#define ACCELERANT_NAME	"virtio_gpu.accelerant"
//#define TRACE_VIRTIO_GPU
#ifdef TRACE_VIRTIO_GPU
#	define TRACE(x...) dprintf(DEVICE_NAME ": " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...)			dprintf("\33[33m" DEVICE_NAME ":\33[0m " x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


static device_manager_info* sDeviceManager;


const char*
get_feature_name(uint64 feature)
{
	switch (feature) {
		case VIRTIO_GPU_F_VIRGL:
			return "virgl";
		case VIRTIO_GPU_F_EDID:
			return "edid";
		case VIRTIO_GPU_F_RESOURCE_UUID:
			return "res_uuid";
		case VIRTIO_GPU_F_RESOURCE_BLOB:
			return "res_blob";
		case VIRTIO_GPU_F_CONTEXT_INIT:
			return "context_init";
	}
	return NULL;
}


static status_t
virtio_gpu_drain_queues(virtio_gpu_driver_info* info)
{
	// The control queue is drained by its interrupt: every request in it is
	// some caller's, finished there.
	while (info->virtio->queue_dequeue(info->cursorQueue, NULL, NULL))
		;

	return B_OK;
}


//	#pragma mark - requests


/*!	Takes \a count contiguous pages of the staging pool. Called with the
	poolLock held.
*/
static int32
staging_alloc(virtio_gpu_driver_info* info, uint32 count)
{
	uint32 run = 0;
	for (uint32 page = 0; page < VIRTIO_GPU_STAGING_PAGES; page++) {
		if ((info->stagingBitmap[page / 32] & (1u << (page % 32))) != 0) {
			run = 0;
			continue;
		}
		if (++run == count) {
			uint32 first = page + 1 - count;
			for (uint32 i = first; i <= page; i++)
				info->stagingBitmap[i / 32] |= 1u << (i % 32);
			return first;
		}
	}
	return -1;
}


static void
staging_free(virtio_gpu_driver_info* info, int32 first, uint32 count)
{
	for (uint32 i = first; i < first + count; i++)
		info->stagingBitmap[i / 32] &= ~(1u << (i % 32));
}


/*!	Returns a request with \a stagingPages pages of the staging pool, waiting
	for requests in flight to finish if there is none.
*/
static virtio_gpu_request*
request_get(virtio_gpu_driver_info* info, uint32 stagingPages)
{
	bigtime_t start = system_time();
	bool warned = false;
	while (true) {
		ConditionVariableEntry entry;
		{
			InterruptsSpinLocker locker(info->poolLock);
			virtio_gpu_request* request = info->freeRequests;
			if (request != NULL) {
				int32 first = -1;
				if (stagingPages > 0)
					first = staging_alloc(info, stagingPages);
				if (stagingPages == 0 || first >= 0) {
					info->freeRequests = request->next;
					request->next = NULL;
					request->stagingFirst = first;
					request->stagingCount = stagingPages;
					return request;
				}
			}
			info->poolCondition.Add(&entry);
		}
		entry.Wait(B_RELATIVE_TIMEOUT, 1000000);
		if (!warned && system_time() - start > 5000000) {
			ERROR("no free request for 5 s\n");
			warned = true;
		}
	}
}


/*!	Returns \a request to the pool. Called with the poolLock held. */
static void
request_put_locked(virtio_gpu_driver_info* info, virtio_gpu_request* request)
{
	if (request->stagingFirst >= 0)
		staging_free(info, request->stagingFirst, request->stagingCount);
	request->stagingFirst = -1;
	request->stagingCount = 0;
	request->timeline = NULL;
	request->next = info->freeRequests;
	info->freeRequests = request;
}


static void
request_put(virtio_gpu_driver_info* info, virtio_gpu_request* request)
{
	{
		InterruptsSpinLocker locker(info->poolLock);
		request_put_locked(info, request);
	}
	info->poolCondition.NotifyAll();
}


static inline void*
request_response(virtio_gpu_driver_info* info, virtio_gpu_request* request)
{
	if (request->responseInStaging) {
		return (void*)(info->stagingBuffer
			+ (request->stagingFirst + request->stagingCount) * B_PAGE_SIZE
			- ROUND_TO_PAGE_SIZE(request->responseSize));
	}
	return (void*)(request->slot + request->cmdSize);
}


/*!	The control queue's interrupt: finishes every request the device has
	answered. Runs in interrupt context.
*/

/*!	Config interrupt: the host changed the display configuration (events_read
	has VIRTIO_GPU_EVENT_DISPLAY). Runs in interrupt context, so it only counts
	the change; the waiters read and acknowledge it.
*/
static void
virtio_gpu_config_changed(void* cookie)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)cookie;
	int32 count = atomic_add(&info->displayEvents, 1) + 1;
	if (count == 0) {
		// zero means "no change seen yet" to the waiters
		atomic_add(&info->displayEvents, 1);
	}
	info->displayCondition.NotifyAll();
}

/*!	Takes the host's answer to \a request. Runs in interrupt context. */
static void
virtio_gpu_complete(virtio_gpu_driver_info* info, virtio_gpu_request* request,
	bool& freed, bool& signalled)
{
	virtio_gpu_timeline* timeline = request->timeline;
	if (timeline != NULL) {
		// signalled in order per timeline; max() all the same
		int64 seqno = request->seqno;
		int64 completed = atomic_get64(&timeline->completed);
		while (completed < seqno) {
			int64 previous = atomic_test_and_set64(&timeline->completed,
				seqno, completed);
			if (previous == completed)
				break;
			completed = previous;
		}
		atomic_add(&timeline->pending, -1);
		signalled = true;
	}

	if (request->detached) {
		virtio_gpu_ctrl_hdr* response
			= (virtio_gpu_ctrl_hdr*)request_response(info, request);
		if (response->type >= VIRTIO_GPU_RESP_ERR_UNSPEC) {
			atomic_add(&info->asyncErrors, 1);
			ERROR("command %#" B_PRIx32 " failed: %#" B_PRIx32 "\n",
				((virtio_gpu_ctrl_hdr*)request->slot)->type,
				response->type);
		}
		InterruptsSpinLocker locker(info->poolLock);
		request_put_locked(info, request);
		freed = true;
	} else if (atomic_test_and_set(&request->done,
			VIRTIO_GPU_REQUEST_DONE, VIRTIO_GPU_REQUEST_PENDING)
			== VIRTIO_GPU_REQUEST_ABANDONED) {
		ERROR("command %#" B_PRIx32 " answered after its caller gave up\n",
			((virtio_gpu_ctrl_hdr*)request->slot)->type);
		atomic_add(&info->abandonedRequests, -1);
		InterruptsSpinLocker locker(info->poolLock);
		request_put_locked(info, request);
		freed = true;
	} else
		request->condition.NotifyAll();
}


static void
virtio_gpu_notify(virtio_gpu_driver_info* info, bool freed, bool signalled)
{
	if (freed)
		info->poolCondition.NotifyAll();
	if (signalled)
		info->fenceCondition.NotifyAll();
}


static int32
virtio_gpu_release_held_answer(timer* heldAnswer)
{
	virtio_gpu_driver_info* info
		= (virtio_gpu_driver_info*)heldAnswer->user_data;
	virtio_gpu_request* request = NULL;
	for (int32 i = 0; i < VIRTIO_GPU_REQUEST_COUNT; i++) {
		if (&info->requests[i].heldAnswer == heldAnswer) {
			request = &info->requests[i];
			break;
		}
	}
	if (request == NULL)
		return B_HANDLED_INTERRUPT;

	request->answerHeld = false;
	bool freed = false;
	bool signalled = false;
	virtio_gpu_complete(info, request, freed, signalled);
	virtio_gpu_notify(info, freed, signalled);
	return B_HANDLED_INTERRUPT;
}


/*!	Testing aid: with "hold_answers <command type>" and "hold_seconds <n>" in
	the virtio_gpu driver settings, the answers to that command are passed on
	only n seconds after the host gave them, as from a host that is slow or
	stuck. Read when the render node is opened.
*/
void
virtio_gpu_read_test_settings(virtio_gpu_driver_info* info)
{
	uint32 command = 0;
	bigtime_t holdTime = 0;
	void* handle = load_driver_settings("virtio_gpu");
	if (handle != NULL) {
		const char* value = get_driver_parameter(handle, "hold_answers", NULL,
			NULL);
		if (value != NULL)
			command = strtoul(value, NULL, 0);
		value = get_driver_parameter(handle, "hold_seconds", NULL, NULL);
		if (value != NULL)
			holdTime = (bigtime_t)strtoul(value, NULL, 0) * 1000000;
		unload_driver_settings(handle);
	}
	if (holdTime <= 0)
		command = 0;

	if ((int32)command != atomic_get(&info->testHoldCommand)) {
		if (command != 0) {
			dprintf(DEVICE_NAME ": testing: answers to command %#" B_PRIx32
				" held back for %" B_PRId64 " s\n", command,
				holdTime / 1000000);
		} else
			dprintf(DEVICE_NAME ": testing: no answers held back\n");
	}
	info->testHoldTime = holdTime;
	atomic_set(&info->testHoldCommand, (int32)command);
}


static void
virtio_gpu_vqwait(void* driverCookie, void* cookie)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)cookie;

	bool freed = false;
	bool signalled = false;
	void* requestCookie;
	while (info->virtio->queue_dequeue(info->controlQueue, &requestCookie,
			NULL)) {
		virtio_gpu_request* request = (virtio_gpu_request*)requestCookie;
		if (request == NULL)
			continue;

		int32 holdCommand = atomic_get(&info->testHoldCommand);
		if (holdCommand != 0
			&& ((virtio_gpu_ctrl_hdr*)request->slot)->type
				== (uint32)holdCommand) {
			request->answerHeld = true;
			request->heldAnswer.user_data = info;
			add_timer(&request->heldAnswer, &virtio_gpu_release_held_answer,
				info->testHoldTime, B_ONE_SHOT_RELATIVE_TIMER);
			continue;
		}

		virtio_gpu_complete(info, request, freed, signalled);
	}

	virtio_gpu_notify(info, freed, signalled);
}


status_t
virtio_gpu_submit(virtio_gpu_driver_info* info, const void* cmd,
	size_t cmdSize, const void* data, size_t dataSize, bool userData,
	void* response, size_t responseSize, virtio_gpu_timeline* timeline,
	uint64 seqno)
{
	const size_t minResponse = sizeof(virtio_gpu_ctrl_hdr);
	const size_t answerSize = response != NULL ? responseSize : minResponse;
	if (cmdSize < sizeof(virtio_gpu_ctrl_hdr) || cmdSize > VIRTIO_GPU_SLOT_SIZE
		|| answerSize < minResponse || dataSize > VIRTIO_GPU_STAGING_SIZE
		|| answerSize > VIRTIO_GPU_STAGING_SIZE) {
		return B_BAD_VALUE;
	}
	if (data == NULL)
		dataSize = 0;

	// a response that doesn't fit the slot goes after the data
	const bool responseInStaging = cmdSize + answerSize > VIRTIO_GPU_SLOT_SIZE;
	uint32 stagingPages = ROUND_TO_PAGE_SIZE(dataSize) / B_PAGE_SIZE;
	if (responseInStaging)
		stagingPages += ROUND_TO_PAGE_SIZE(answerSize) / B_PAGE_SIZE;

	virtio_gpu_request* request = request_get(info, stagingPages);
	request->cmdSize = cmdSize;
	request->responseSize = answerSize;
	request->responseInStaging = responseInStaging;
	request->detached = response == NULL;
	request->done = VIRTIO_GPU_REQUEST_PENDING;
	request->timeline = timeline;
	request->seqno = seqno;

	addr_t stagingAddress = info->stagingBuffer
		+ (addr_t)request->stagingFirst * B_PAGE_SIZE;
	phys_addr_t stagingPhysAddr = info->stagingPhysAddr
		+ (phys_addr_t)request->stagingFirst * B_PAGE_SIZE;
	if (dataSize > 0) {
		status_t status;
		if (userData) {
			status = IS_USER_ADDRESS(data)
				? user_memcpy((void*)stagingAddress, data, dataSize)
				: B_BAD_ADDRESS;
		} else {
			memcpy((void*)stagingAddress, data, dataSize);
			status = B_OK;
		}
		if (status != B_OK) {
			request_put(info, request);
			return status;
		}
	}

	memcpy((void*)request->slot, cmd, cmdSize);
	virtio_gpu_ctrl_hdr* hdr = (virtio_gpu_ctrl_hdr*)request->slot;
	if (timeline != NULL) {
		hdr->flags |= VIRTIO_GPU_FLAG_FENCE;
		hdr->fence_id = atomic_add64(&info->fenceId, 1) + 1;
		atomic_add(&timeline->pending, 1);
	} else {
		hdr->flags &= ~VIRTIO_GPU_FLAG_FENCE;
		hdr->fence_id = 0;
	}
	void* answer = request_response(info, request);
	memset(answer, 0, answerSize);

	physical_entry entries[3];
	size_t count = 0;
	entries[count++] = { request->slotPhysAddr, cmdSize };
	if (dataSize > 0)
		entries[count++] = { stagingPhysAddr, dataSize };
	if (responseInStaging) {
		entries[count++] = { stagingPhysAddr
			+ (request->stagingCount * B_PAGE_SIZE
				- ROUND_TO_PAGE_SIZE(answerSize)), answerSize };
	} else
		entries[count++] = { request->slotPhysAddr + cmdSize, answerSize };

	// Once queued, a detached request belongs to the interrupt.
	status_t status;
	while ((status = info->virtio->queue_request_v(info->controlQueue,
			entries, count - 1, 1, request)) == B_BUSY) {
		ConditionVariableEntry entry;
		info->poolCondition.Add(&entry);
		entry.Wait(B_RELATIVE_TIMEOUT, 1000);
	}
	if (status != B_OK) {
		if (timeline != NULL)
			atomic_add(&timeline->pending, -1);
		request_put(info, request);
		return status;
	}
	if (response == NULL)
		return B_OK;

	// A fenced command completes once the host GPU has finished it, which
	// may take a while: sleep, don't spin. A host that never answers (its
	// renderer failed to start, say) must not hang the caller: give up
	// after VIRTIO_GPU_COMMAND_TIMEOUT and leave the request to the
	// interrupt handler, which recycles it should the answer come after all.
	const bigtime_t deadline = system_time() + VIRTIO_GPU_COMMAND_TIMEOUT;
	while (atomic_get(&request->done) == VIRTIO_GPU_REQUEST_PENDING) {
		ConditionVariableEntry entry;
		request->condition.Add(&entry);
		if (atomic_get(&request->done) != VIRTIO_GPU_REQUEST_PENDING)
			break;
		entry.Wait(B_ABSOLUTE_TIMEOUT, deadline);
		if (system_time() < deadline)
			continue;
		if (atomic_test_and_set(&request->done, VIRTIO_GPU_REQUEST_ABANDONED,
				VIRTIO_GPU_REQUEST_PENDING) == VIRTIO_GPU_REQUEST_PENDING) {
			atomic_add(&info->abandonedRequests, 1);
			ERROR("command %#" B_PRIx32 ": no answer from the host after %"
				B_PRId64 " s, giving up\n", hdr->type,
				(int64)(VIRTIO_GPU_COMMAND_TIMEOUT / 1000000));
			return B_TIMED_OUT;
		}
	}

	memcpy(response, answer, responseSize);
	request_put(info, request);
	return B_OK;
}


/*!	Sends \a cmd and waits for \a response. When \a headerSize is not 0,
	the first \a headerSize bytes of the command and the rest go in separate
	descriptors, as Linux does for commands with trailing data: Parallels
	Desktop fails RESOURCE_ATTACH_BACKING with ERR_INVALID_PARAMETER when its
	memory entries share the header's descriptor.

	Not fenced: the device answers once it has processed the command.
*/
status_t
virtio_gpu_send_cmd(virtio_gpu_driver_info* info, void *cmd, size_t cmdSize, void *response,
    size_t responseSize, size_t headerSize = 0)
{
	if (headerSize != 0 && headerSize < cmdSize) {
		return virtio_gpu_submit(info, cmd, headerSize,
			(uint8*)cmd + headerSize, cmdSize - headerSize, false, response,
			responseSize);
	}
	return virtio_gpu_submit(info, cmd, cmdSize, NULL, 0, false, response,
		responseSize);
}


status_t
virtio_gpu_response_status(const virtio_gpu_ctrl_hdr& response)
{
	switch (response.type) {
		case VIRTIO_GPU_RESP_OK_NODATA:
		case VIRTIO_GPU_RESP_OK_DISPLAY_INFO:
		case VIRTIO_GPU_RESP_OK_CAPSET_INFO:
		case VIRTIO_GPU_RESP_OK_CAPSET:
		case VIRTIO_GPU_RESP_OK_EDID:
		case VIRTIO_GPU_RESP_OK_RESOURCE_UUID:
		case VIRTIO_GPU_RESP_OK_MAP_INFO:
			return B_OK;
		case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
			return B_NO_MEMORY;
		case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
		case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
		case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
		case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
			return B_BAD_VALUE;
		default:
			return B_ERROR;
	}
}


/*!	Asks the host for the configuration of scanout 0. Called with the
	commandLock held.
*/
status_t
virtio_gpu_get_display_info(virtio_gpu_driver_info* info, uint32& width,
	uint32& height, bool& enabled)
{
	CALLED();
	struct virtio_gpu_ctrl_hdr hdr = {};
	struct virtio_gpu_resp_display_info displayInfo = {};

	hdr.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

	status_t status = virtio_gpu_send_cmd(info, &hdr, sizeof(hdr), &displayInfo, sizeof(displayInfo));
	if (status != B_OK)
		return status;

	if (displayInfo.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
		ERROR("failed getting display info\n");
		return B_ERROR;
	}

	enabled = displayInfo.pmodes[0].enabled != 0;
	width = displayInfo.pmodes[0].r.width;
	height = displayInfo.pmodes[0].r.height;
	TRACE("virtio_gpu_get_display_info width %" B_PRIu32 " height %" B_PRIu32
		" enabled %d\n", width, height, enabled);

	return B_OK;
}


status_t
virtio_gpu_get_edids(virtio_gpu_driver_info* info, int scanout)
{
	CALLED();
	struct virtio_gpu_cmd_get_edid getEdid = {};
	struct virtio_gpu_resp_edid response = {};
	getEdid.hdr.type = VIRTIO_GPU_CMD_GET_EDID;
	getEdid.scanout = scanout;

	status_t status = virtio_gpu_send_cmd(info, &getEdid, sizeof(getEdid), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.hdr.type != VIRTIO_GPU_RESP_OK_EDID) {
		ERROR("failed getting edids %d\n", response.hdr.type);
		return B_ERROR;
	}

	info->sharedInfo->has_edid = true;
	memcpy(&info->sharedInfo->edid_raw, response.edid, sizeof(edid1_raw));
	TRACE("virtio_gpu_get_edids success\n");

	return B_OK;
}


status_t
virtio_gpu_create_2d(virtio_gpu_driver_info* info, int resourceId, int width, int height)
{
	CALLED();
	struct virtio_gpu_resource_create_2d resource = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resource.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
	resource.resource_id = resourceId;
	resource.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
	resource.width = width;
	resource.height = height;

	status_t status = virtio_gpu_send_cmd(info, &resource, sizeof(resource), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("viogpu_create_2d: failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_unref(virtio_gpu_driver_info* info, int resourceId)
{
	CALLED();
	struct virtio_gpu_resource_unref resource = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resource.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
	resource.resource_id = resourceId;

	status_t status = virtio_gpu_send_cmd(info, &resource, sizeof(resource), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_unref: failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_attach_backing(virtio_gpu_driver_info* info, int resourceId)
{
	CALLED();
	struct virtio_gpu_resource_attach_backing_entries {
		struct virtio_gpu_resource_attach_backing backing;
		struct virtio_gpu_mem_entry entries[16];
	} _PACKED backing = {};
	struct virtio_gpu_ctrl_hdr response = {};

	physical_entry entries[16] = {};
	status_t status = get_memory_map((void*)info->framebuffer, info->framebufferSize, entries, 16);
	if (status != B_OK) {
		ERROR("virtio_gpu_attach_backing get_memory_map failed: %s\n", strerror(status));
		return status;
	}

	backing.backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
	backing.backing.resource_id = resourceId;
	for (int i = 0; i < 16; i++) {
		if (entries[i].size == 0)
			break;
		TRACE("virtio_gpu_attach_backing %d %" B_PRIxPHYSADDR " %" B_PRIxPHYSADDR "\n", i,
			entries[i].address, entries[i].size);
		backing.entries[i].addr = entries[i].address;
		backing.entries[i].length = entries[i].size;
		backing.backing.nr_entries++;
	}

	// Send only the entries in use, in their own descriptor.
	size_t cmdSize = sizeof(backing.backing)
		+ backing.backing.nr_entries * sizeof(backing.entries[0]);
	status = virtio_gpu_send_cmd(info, &backing, cmdSize, &response, sizeof(response),
		sizeof(backing.backing));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_attach_backing failed: %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_detach_backing(virtio_gpu_driver_info* info, int resourceId)
{
	CALLED();
	struct virtio_gpu_resource_detach_backing backing;
	struct virtio_gpu_ctrl_hdr response = {};

	backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING;
	backing.resource_id = resourceId;

	status_t status = virtio_gpu_send_cmd(info, &backing, sizeof(backing), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_detach_backing failed: %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_set_scanout(virtio_gpu_driver_info* info, int scanoutId, int resourceId,
    uint32 width, uint32 height)
{
	CALLED();
	struct virtio_gpu_set_scanout set_scanout = {};
	struct virtio_gpu_ctrl_hdr response = {};

	set_scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
	set_scanout.scanout_id = scanoutId;
	set_scanout.resource_id = resourceId;
	set_scanout.r.width = width;
	set_scanout.r.height = height;

	status_t status = virtio_gpu_send_cmd(info, &set_scanout, sizeof(set_scanout), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_set_scanout failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_transfer_to_host_2d(virtio_gpu_driver_info* info, int resourceId,
    uint32 width, uint32 height)
{
	struct virtio_gpu_transfer_to_host_2d transferToHost = {};
	struct virtio_gpu_ctrl_hdr response = {};

	transferToHost.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
	transferToHost.resource_id = resourceId;
	transferToHost.r.width = width;
	transferToHost.r.height = height;

	status_t status = virtio_gpu_send_cmd(info, &transferToHost, sizeof(transferToHost), &response,
		sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_transfer_to_host_2d failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_gpu_flush_resource(virtio_gpu_driver_info* info, int resourceId, uint32 width,
    uint32 height)
{
	struct virtio_gpu_resource_flush resourceFlush = {};
	struct virtio_gpu_ctrl_hdr response = {};

	resourceFlush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
	resourceFlush.resource_id = resourceId;
	resourceFlush.r.width = width;
	resourceFlush.r.height = height;

	status_t status = virtio_gpu_send_cmd(info, &resourceFlush, sizeof(resourceFlush), &response, sizeof(response));
	if (status != B_OK)
		return status;

	if (response.type != VIRTIO_GPU_RESP_OK_NODATA) {
		ERROR("virtio_gpu_flush_resource failed %d\n", response.type);
		return B_ERROR;
	}

	return B_OK;
}


status_t
virtio_update_thread(void *arg)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)arg;
	virtio_gpu_shared_info* shared = info->sharedInfo;
	virtio_gpu_damage_state damage = { atomic_get(&shared->damage_sequence),
		false };

	while (info->updateThreadRunning) {
		bigtime_t start = system_time();
		if (virtio_gpu_should_refresh(atomic_get(&shared->damage_reporting) != 0,
				atomic_get(&shared->damage_sequence), &damage)) {
			// not held while sleeping: every other command waits for it
			MutexLocker commandLocker(&info->commandLock);
			virtio_gpu_transfer_to_host_2d(info, info->displayResourceId,
				info->displayWidth, info->displayHeight);
			virtio_gpu_flush_resource(info, info->displayResourceId,
				info->displayWidth, info->displayHeight);
		}
		bigtime_t delay = system_time() - start;
		if (delay < 20000)
			snooze(20000 - delay);
	}
	return B_OK;
}


status_t
virtio_gpu_set_display_mode(virtio_gpu_driver_info* info, display_mode *mode)
{
	CALLED();

	// every resource is backed by the one framebuffer area, so a mode must
	// fit into it (the host would otherwise read past its end)
	if (mode->virtual_width == 0 || mode->virtual_height == 0
		|| mode->virtual_width > info->framebufferWidth
		|| mode->virtual_height > info->framebufferHeight) {
		ERROR("set_display_mode: %" B_PRIu16 " x %" B_PRIu16 " does not fit the "
			"%" B_PRIu32 " x %" B_PRIu32 " framebuffer\n", mode->virtual_width,
			mode->virtual_height, info->framebufferWidth, info->framebufferHeight);
		return B_BAD_VALUE;
	}

	// Switch without ever leaving the display without a valid resource: set
	// up the new resource and show it first, and only then release the old
	// one. Until the new resource is on screen any failure only undoes the
	// new one, so the current mode stays exactly as it was.
	const int oldResourceId = info->displayResourceId;
	const int newResourceId = oldResourceId + 1;
	const uint32 width = mode->virtual_width;
	const uint32 height = mode->virtual_height;

	TRACE("virtio_gpu_set_display_mode %" B_PRIu32 " %" B_PRIu32 "\n", width,
		height);

	status_t status = virtio_gpu_create_2d(info, newResourceId, width, height);
	if (status != B_OK)
		return status;

	status = virtio_gpu_attach_backing(info, newResourceId);
	if (status != B_OK)
		goto err1;

	// the new resource's content, before it is shown
	status = virtio_gpu_transfer_to_host_2d(info, newResourceId, width, height);
	if (status != B_OK)
		goto err2;

	status = virtio_gpu_set_scanout(info, 0, newResourceId, width, height);
	if (status != B_OK)
		goto err2;

	// the new mode is on screen: from here on there is no going back
	info->displayResourceId = newResourceId;
	info->displayWidth = width;
	info->displayHeight = height;
	{
		virtio_gpu_shared_info& sharedInfo = *info->sharedInfo;
		sharedInfo.frame_buffer_area = info->framebufferArea;
		sharedInfo.frame_buffer = (uint8*)info->framebuffer;
		sharedInfo.bytes_per_row = width * 4;
		sharedInfo.current_mode.virtual_width = width;
		sharedInfo.current_mode.virtual_height = height;
		sharedInfo.current_mode.space = B_RGB32;
		sharedInfo.current_mode.timing = mode->timing;
	}

	// failures below only cost host memory or a frame; the update thread
	// flushes again shortly
	virtio_gpu_flush_resource(info, newResourceId, width, height);
	virtio_gpu_detach_backing(info, oldResourceId);
	virtio_gpu_unref(info, oldResourceId);
	return B_OK;

err2:
	virtio_gpu_detach_backing(info, newResourceId);
err1:
	virtio_gpu_unref(info, newResourceId);
	return status;
}


//	#pragma mark - device module API


/*!	Enumerates the capability sets for the render node. */
static void
virtio_gpu_read_capsets(virtio_gpu_driver_info* info)
{
	info->numCapsets = 0;
	if ((info->features & VIRTIO_GPU_F_VIRGL) == 0)
		return;

	uint32 count = 0;
	if (info->virtio->read_device_config(info->virtio_device,
			offsetof(struct virtio_gpu_config, num_capsets), &count,
			sizeof(count)) != B_OK) {
		return;
	}
	if (count > VIRTIO_GPU_MAX_CAPSETS)
		count = VIRTIO_GPU_MAX_CAPSETS;

	for (uint32 i = 0; i < count; i++) {
		struct virtio_gpu_get_capset_info request = {};
		struct virtio_gpu_resp_capset_info response = {};
		request.hdr.type = VIRTIO_GPU_CMD_GET_CAPSET_INFO;
		request.capset_index = i;
		status_t status = virtio_gpu_submit(info, &request, sizeof(request),
			NULL, 0, false, &response, sizeof(response));
		if (status == B_TIMED_OUT) {
			ERROR("no capset info from the host, 3D unavailable\n");
			break;
		}
		if (status != B_OK
			|| response.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
			ERROR("capset %" B_PRIu32 ": no info\n", i);
			continue;
		}
		virtio_gpu_capset& capset = info->capsets[info->numCapsets++];
		capset.id = response.capset_id;
		capset.maxVersion = response.capset_max_version;
		capset.maxSize = response.capset_max_size;
		dprintf(DEVICE_NAME ": capset %" B_PRIu32 ", version %" B_PRIu32
			", %" B_PRIu32 " bytes\n", capset.id, capset.maxVersion,
			capset.maxSize);
	}
}


static void
virtio_gpu_uninit_requests(virtio_gpu_driver_info* info)
{
	delete[] info->requests;
	info->requests = NULL;
	info->freeRequests = NULL;
	delete_area(info->requestArea);
	info->requestArea = -1;
	delete_area(info->stagingArea);
	info->stagingArea = -1;
}


/*!	The request slots and the staging pool: physically contiguous, so that
	each command, its data and its response take one descriptor apiece.
*/
static status_t
virtio_gpu_init_requests(virtio_gpu_driver_info* info)
{
	B_INITIALIZE_SPINLOCK(&info->poolLock);
	info->poolCondition.Init(info, "virtio_gpu pool");
	info->fenceCondition.Init(&info->fenceId, "virtio_gpu fence");
	info->displayCondition.Init(&info->displayEvents, "virtio_gpu display");
	info->displayEvents = 1;
		// 0 is no change seen yet
	memset(info->stagingBitmap, 0, sizeof(info->stagingBitmap));

	info->requestArea = create_area("virtio_gpu requests",
		(void**)&info->requestBuffer, B_ANY_KERNEL_BLOCK_ADDRESS,
		VIRTIO_GPU_REQUEST_COUNT * VIRTIO_GPU_SLOT_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	info->stagingArea = create_area("virtio_gpu staging",
		(void**)&info->stagingBuffer, B_ANY_KERNEL_BLOCK_ADDRESS,
		VIRTIO_GPU_STAGING_POOL_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	info->requests = new(std::nothrow)
		virtio_gpu_request[VIRTIO_GPU_REQUEST_COUNT];
	if (info->requestArea < 0 || info->stagingArea < 0
		|| info->requests == NULL) {
		virtio_gpu_uninit_requests(info);
		return B_NO_MEMORY;
	}

	physical_entry entry;
	status_t status = get_memory_map((void*)info->requestBuffer, B_PAGE_SIZE,
		&entry, 1);
	if (status == B_OK) {
		info->requestPhysAddr = entry.address;
		status = get_memory_map((void*)info->stagingBuffer, B_PAGE_SIZE,
			&entry, 1);
		info->stagingPhysAddr = entry.address;
	}
	if (status != B_OK) {
		virtio_gpu_uninit_requests(info);
		return status;
	}

	info->freeRequests = NULL;
	info->abandonedRequests = 0;
	info->testHoldCommand = 0;
	info->testHoldTime = 0;
	for (int32 i = VIRTIO_GPU_REQUEST_COUNT - 1; i >= 0; i--) {
		virtio_gpu_request& request = info->requests[i];
		request.slot = info->requestBuffer + i * VIRTIO_GPU_SLOT_SIZE;
		request.slotPhysAddr = info->requestPhysAddr
			+ i * VIRTIO_GPU_SLOT_SIZE;
		request.stagingFirst = -1;
		request.stagingCount = 0;
		request.answerHeld = false;
		request.timeline = NULL;
		request.condition.Init(&request, "virtio_gpu request");
		request.next = info->freeRequests;
		info->freeRequests = &request;
	}
	return B_OK;
}


static status_t
virtio_gpu_init_hw(virtio_gpu_driver_info* info)
{
	CALLED();

	device_node* parent = sDeviceManager->get_parent_node(info->node);
	sDeviceManager->get_driver(parent, (driver_module_info**)&info->virtio,
		(void**)&info->virtio_device);
	sDeviceManager->put_node(parent);

	info->virtio->negotiate_features(info->virtio_device,
		VIRTIO_GPU_F_EDID | VIRTIO_GPU_F_VIRGL | VIRTIO_GPU_F_RESOURCE_BLOB
			| VIRTIO_GPU_F_CONTEXT_INIT,
		&info->features, &get_feature_name);

	// Find the host-visible region. Blob resources mapped by the device appear
	// there; nothing is mapped until a context asks for a blob, so the region
	// is only recorded here, not mapped.
	info->hostVisibleAddress = 0;
	info->hostVisibleSize = 0;
	if (info->virtio->get_shared_memory_region != NULL) {
		status_t shmStatus = info->virtio->get_shared_memory_region(
			info->virtio_device, VIRTIO_GPU_SHM_ID_HOST_VISIBLE,
			&info->hostVisibleAddress, &info->hostVisibleSize);
		if (shmStatus == B_OK) {
			dprintf(DEVICE_NAME ": host-visible memory at %#" B_PRIxPHYSADDR
				", %" B_PRIu64 " MiB\n", info->hostVisibleAddress,
				info->hostVisibleSize / (1024 * 1024));
		} else {
			info->hostVisibleAddress = 0;
			info->hostVisibleSize = 0;
			dprintf(DEVICE_NAME ": no host-visible memory (%s)\n",
				strerror(shmStatus));
		}
	}

	// Setup queues
	::virtio_queue virtioQueues[2];
	status_t status = info->virtio->alloc_queues(info->virtio_device, 2,
		virtioQueues, NULL);
	if (status != B_OK) {
		ERROR("queue allocation failed (%s)\n", strerror(status));
		return status;
	}

	info->controlQueue = virtioQueues[0];
	info->cursorQueue = virtioQueues[1];

	status = virtio_gpu_init_requests(info);
	if (status != B_OK)
		goto err1;
	mutex_init(&info->commandLock, "virtiogpu command lock");

	// Setup interrupt
	status = info->virtio->setup_interrupt(info->virtio_device,
		virtio_gpu_config_changed, info);
	if (status != B_OK) {
		ERROR("interrupt setup failed (%s)\n", strerror(status));
		goto err2;
	}

	status = info->virtio->queue_setup_interrupt(info->controlQueue,
		virtio_gpu_vqwait, info);
	if (status != B_OK) {
		ERROR("queue interrupt setup failed (%s)\n", strerror(status));
		goto err3;
	}

	virtio_gpu_read_capsets(info);
	return B_OK;

err3:
	info->virtio->free_interrupts(info->virtio_device);
err2:
	mutex_destroy(&info->commandLock);
	virtio_gpu_uninit_requests(info);
err1:
	info->virtio->free_queues(info->virtio_device);
	return status;
}


static void
virtio_gpu_uninit_hw(virtio_gpu_driver_info* info)
{
	CALLED();

	for (int32 i = 0; i < VIRTIO_GPU_REQUEST_COUNT; i++) {
		if (info->requests[i].answerHeld)
			cancel_timer(&info->requests[i].heldAnswer);
	}
	if (info->abandonedRequests > 0) {
		dprintf(DEVICE_NAME ": %" B_PRId32 " commands never answered, "
			"reset\n", info->abandonedRequests);
	}
	info->virtio->free_interrupts(info->virtio_device);
	mutex_destroy(&info->commandLock);
	info->virtio->free_queues(info->virtio_device);
	virtio_gpu_uninit_requests(info);

	while (info->hostmemRanges != NULL) {
		virtio_gpu_hostmem_range* range = info->hostmemRanges;
		info->hostmemRanges = range->next;
		free(range);
	}
}


/*!	The queues, interrupts and buffers are shared by the display and the
	render node, and set up while either is open.
*/
status_t
virtio_gpu_acquire_hw(virtio_gpu_driver_info* info)
{
	MutexLocker locker(&info->hwLock);
	if (info->hwRefCount == 0) {
		status_t status = virtio_gpu_init_hw(info);
		if (status != B_OK)
			return status;
	}
	info->hwRefCount++;
	return B_OK;
}


void
virtio_gpu_release_hw(virtio_gpu_driver_info* info)
{
	MutexLocker locker(&info->hwLock);
	if (--info->hwRefCount == 0)
		virtio_gpu_uninit_hw(info);
}


static status_t
virtio_gpu_init_device(void* _info, void** _cookie)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;
	status_t status = virtio_gpu_acquire_hw(info);
	if (status != B_OK)
		return status;
	*_cookie = info;
	return B_OK;
}


static void
virtio_gpu_uninit_device(void* _cookie)
{
	virtio_gpu_release_hw((virtio_gpu_driver_info*)_cookie);
}


/*!	Undoes virtio_gpu_setup_display(), also a partial one. Called with the
	openLock held, when the last handle goes away (or the first open fails).
*/
static void
virtio_gpu_teardown_display(virtio_gpu_driver_info* info)
{
	CALLED();

	// stop the update thread first: it uses the resource and the framebuffer
	if (info->updateThread >= 0) {
		info->updateThreadRunning = false;
		status_t result;
		wait_for_thread(info->updateThread, &result);
		info->updateThread = -1;
	}

	if (info->displayResourceId > 0) {
		MutexLocker commandLocker(&info->commandLock);
		virtio_gpu_set_scanout(info, 0, 0, 0, 0);
		virtio_gpu_detach_backing(info, info->displayResourceId);
		virtio_gpu_unref(info, info->displayResourceId);
		info->displayResourceId = 0;
	}
	virtio_gpu_drain_queues(info);

	delete_area(info->framebufferArea);
	info->framebufferArea = -1;
	info->framebuffer = 0;
	delete_area(info->sharedArea);
	info->sharedArea = -1;
	info->sharedInfo = NULL;
}


/*!	Sets up the display for the first open: the area shared with the
	accelerant, the framebuffer, the host resource and scanout, and the update
	thread. Called with the openLock held.
*/
static status_t
virtio_gpu_setup_display(virtio_gpu_driver_info* info)
{
	CALLED();
	size_t sharedSize = (sizeof(virtio_gpu_shared_info) + 7) & ~7;
	status_t status;
	bool enabled;

	info->sharedArea = create_area("virtio_gpu shared info",
		(void**)&info->sharedInfo, B_ANY_KERNEL_ADDRESS,
		ROUND_TO_PAGE_SIZE(sharedSize), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (info->sharedArea < 0)
		return info->sharedArea;
	memset(info->sharedInfo, 0, sizeof(virtio_gpu_shared_info));

	{
		MutexLocker commandLocker(&info->commandLock);

		// so we can fit every mode
		info->framebufferWidth = 3840;
		info->framebufferHeight = 2160;
		info->sharedInfo->max_width = info->framebufferWidth;
		info->sharedInfo->max_height = info->framebufferHeight;

		status = virtio_gpu_get_display_info(info, info->displayWidth,
			info->displayHeight, enabled);
		if (status == B_OK && !enabled) {
			ERROR("pmodes[0] is not enabled\n");
			status = B_BAD_VALUE;
		}
		if (status != B_OK)
			goto error;

		if ((info->features & VIRTIO_GPU_F_EDID) != 0)
			virtio_gpu_get_edids(info, 0);

		// create framebuffer area
		info->framebufferSize = 4 * info->framebufferWidth * info->framebufferHeight;
		info->framebufferArea = create_area("virtio_gpu framebuffer",
			(void**)&info->framebuffer, B_ANY_KERNEL_ADDRESS, info->framebufferSize,
			B_FULL_LOCK | B_CONTIGUOUS, B_READ_AREA | B_WRITE_AREA);
		if (info->framebufferArea < B_OK) {
			status = info->framebufferArea;
			goto error;
		}

		status = virtio_gpu_create_2d(info, 1, info->displayWidth,
			info->displayHeight);
		if (status != B_OK)
			goto error;
		info->displayResourceId = 1;

		status = virtio_gpu_attach_backing(info, info->displayResourceId);
		if (status != B_OK)
			goto error;

		status = virtio_gpu_set_scanout(info, 0, info->displayResourceId,
			info->displayWidth, info->displayHeight);
		if (status != B_OK)
			goto error;
	}

	{
		virtio_gpu_shared_info& sharedInfo = *info->sharedInfo;
		sharedInfo.frame_buffer_area = info->framebufferArea;
		sharedInfo.frame_buffer = (uint8*)info->framebuffer;
		sharedInfo.bytes_per_row = info->displayWidth * 4;
		sharedInfo.current_mode.virtual_width = info->displayWidth;
		sharedInfo.current_mode.virtual_height = info->displayHeight;
		sharedInfo.current_mode.space = B_RGB32;
	}

	info->updateThreadRunning = true;
	info->updateThread = spawn_kernel_thread(virtio_update_thread,
		"virtio_gpu update", B_DISPLAY_PRIORITY, info);
	if (info->updateThread < B_OK) {
		status = info->updateThread;
		info->updateThread = -1;
		goto error;
	}
	resume_thread(info->updateThread);
	return B_OK;

error:
	virtio_gpu_teardown_display(info);
	return status;
}


/*!	Waits for the host to change the size it wants for scanout 0, see
	VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY.
*/
static status_t
virtio_gpu_wait_for_host_display(virtio_gpu_driver_info* info,
	virtio_gpu_host_display& display)
{
	if (display.count != 0) {
		bigtime_t timeout = display.timeout;
		if (timeout < 0)
			timeout = 0;
		while ((uint32)atomic_get(&info->displayEvents) == display.count) {
			ConditionVariableEntry entry;
			info->displayCondition.Add(&entry);
			if ((uint32)atomic_get(&info->displayEvents) != display.count)
				break;
			status_t status = entry.Wait(B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT,
				timeout);
			if (status == B_TIMED_OUT || status == B_WOULD_BLOCK)
				break;
			if (status != B_OK)
				return status;
		}
	}

	// Acknowledge the events, then ask: a change after this is counted again.
	uint32 events = 0;
	info->virtio->read_device_config(info->virtio_device,
		offsetof(struct virtio_gpu_config, events_read), &events,
		sizeof(events));
	if (events != 0) {
		info->virtio->write_device_config(info->virtio_device,
			offsetof(struct virtio_gpu_config, events_clear), &events,
			sizeof(events));
	}

	display.count = (uint32)atomic_get(&info->displayEvents);
	bool enabled = false;
	MutexLocker commandLocker(&info->commandLock);
	status_t status = virtio_gpu_get_display_info(info, display.width,
		display.height, enabled);
	display.enabled = enabled;
	return status;
}


static status_t
virtio_gpu_open(void* _info, const char* path, int openMode, void** _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_info;

	virtio_gpu_handle* handle = (virtio_gpu_handle*)malloc(
		sizeof(virtio_gpu_handle));
	if (handle == NULL)
		return B_NO_MEMORY;
	handle->info = info;

	// app_server opens the device once; accelerant clones (BWindowScreen)
	// open it again and must share the display, not set up a new one
	MutexLocker openLocker(&info->openLock);
	if (info->openCount == 0) {
		status_t status = virtio_gpu_setup_display(info);
		if (status != B_OK) {
			ERROR("open: display setup failed: %s\n", strerror(status));
			free(handle);
			return status;
		}
	}
	info->openCount++;

	*_cookie = handle;
	return B_OK;
}


static status_t
virtio_gpu_close(void* cookie)
{
	CALLED();
	// nothing to do per handle: the display is shared and torn down in free
	// once the last handle is gone
	return B_OK;
}


static status_t
virtio_gpu_free(void* cookie)
{
	CALLED();
	virtio_gpu_handle* handle = (virtio_gpu_handle*)cookie;
	virtio_gpu_driver_info* info = handle->info;

	MutexLocker openLocker(&info->openLock);
	if (--info->openCount == 0)
		virtio_gpu_teardown_display(info);

	free(handle);
	return B_OK;
}



static status_t
virtio_gpu_read(void* cookie, off_t pos, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
virtio_gpu_write(void* cookie, off_t pos, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
virtio_gpu_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	CALLED();
	virtio_gpu_handle* handle = (virtio_gpu_handle*)cookie;
	virtio_gpu_driver_info* info = handle->info;

	// TRACE("ioctl(op = %lx)\n", op);

	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			dprintf(DEVICE_NAME ": acc: %s\n", ACCELERANT_NAME);
			if (user_strlcpy((char*)buffer, ACCELERANT_NAME,
					B_FILE_NAME_LENGTH) < B_OK)
				return B_BAD_ADDRESS;

			return B_OK;

		// needed to share data between kernel and accelerant
		case VIRTIO_GPU_GET_PRIVATE_DATA:
			return user_memcpy(buffer, &info->sharedArea, sizeof(area_id));

		// the accelerant's clone info: the device path below /dev, which
		// a clone opens to share this display
		case VIRTIO_GPU_GET_DEVICE_NAME:
			if (user_strlcpy((char*)buffer, info->deviceName,
					B_PATH_NAME_LENGTH) < B_OK)
				return B_BAD_ADDRESS;
			return B_OK;

		case VIRTIO_GPU_SET_DISPLAY_MODE:
		{
			if (length != sizeof(display_mode))
				return B_BAD_VALUE;

			display_mode mode;
			if (user_memcpy(&mode, buffer, sizeof(display_mode)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker commandLocker(&info->commandLock);

			return virtio_gpu_set_display_mode(info, &mode);
		}

		case VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY:
		{
			virtio_gpu_host_display display;
			if (length != sizeof(display))
				return B_BAD_VALUE;
			if (user_memcpy(&display, buffer, sizeof(display)) != B_OK)
				return B_BAD_ADDRESS;

			status_t status = virtio_gpu_wait_for_host_display(info, display);
			if (status != B_OK)
				return status;
			return user_memcpy(buffer, &display, sizeof(display));
		}
		default:
			ERROR("ioctl: unknown message %" B_PRIx32 "\n", op);
			break;
	}


	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
virtio_gpu_supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	uint16 deviceType;

	// make sure parent is really the Virtio bus manager
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "virtio"))
		return 0.0;

	// check whether it's really a Virtio GPU device
	if (sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK || deviceType != VIRTIO_DEVICE_ID_GPU)
		return 0.0;

	TRACE("Virtio gpu device found!\n");

	return 0.6;
}


static status_t
virtio_gpu_register_device(device_node* node)
{
	CALLED();

	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Virtio GPU"} },
		{ NULL }
	};

	return sDeviceManager->register_node(node, VIRTIO_GPU_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
virtio_gpu_init_driver(device_node* node, void** cookie)
{
	CALLED();

	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)malloc(
		sizeof(virtio_gpu_driver_info));
	if (info == NULL)
		return B_NO_MEMORY;

	memset((void*)info, 0, sizeof(*info));

	info->framebufferArea = -1;
	info->sharedArea = -1;
	info->requestArea = -1;
	info->stagingArea = -1;
	info->updateThread = -1;
	info->nextResourceId = VIRTIO_GPU_FIRST_RENDER_RESOURCE;
	info->nextContextId = 1;
	mutex_init(&info->hostmemLock, "virtio_gpu host memory");
	mutex_init(&info->openLock, "virtio_gpu open lock");
	mutex_init(&info->hwLock, "virtio_gpu hardware lock");

	info->node = node;

	*cookie = info;
	return B_OK;
}


static void
virtio_gpu_uninit_driver(void* _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_cookie;
	mutex_destroy(&info->openLock);
	mutex_destroy(&info->hwLock);
	mutex_destroy(&info->hostmemLock);
	free(info);
}


static status_t
virtio_gpu_register_child_devices(void* _cookie)
{
	CALLED();
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)_cookie;
	status_t status;

	int32 id = sDeviceManager->create_id(VIRTIO_GPU_DEVICE_ID_GENERATOR);
	if (id < 0)
		return id;

	snprintf(info->deviceName, sizeof(info->deviceName),
		"graphics/virtio/%" B_PRId32, id);

	status = sDeviceManager->publish_device(info->node, info->deviceName,
		VIRTIO_GPU_DEVICE_MODULE_NAME);
	if (status != B_OK) {
		sDeviceManager->free_id(VIRTIO_GPU_DEVICE_ID_GENERATOR, id);
		info->deviceName[0] = '\0';
		return status;
	}

	// The render node for 3D contexts. Whether the host has 3D support is
	// only known once the features are negotiated: opening it fails if not.
	snprintf(info->renderName, sizeof(info->renderName),
		"gpu/virtio_gpu/%" B_PRId32, id);
	if (sDeviceManager->publish_device(info->node, info->renderName,
			VIRTIO_GPU_RENDER_MODULE_NAME) != B_OK) {
		ERROR("cannot publish %s\n", info->renderName);
		info->renderName[0] = '\0';
	}

	return B_OK;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager},
	{}
};

struct device_module_info sVirtioGpuDevice = {
	{
		VIRTIO_GPU_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	virtio_gpu_init_device,
	virtio_gpu_uninit_device,
	NULL, // remove,

	virtio_gpu_open,
	virtio_gpu_close,
	virtio_gpu_free,
	virtio_gpu_read,
	virtio_gpu_write,
	NULL,	// io
	virtio_gpu_ioctl,

	NULL,	// select
	NULL,	// deselect
};

struct driver_module_info sVirtioGpuDriver = {
	{
		VIRTIO_GPU_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	virtio_gpu_supports_device,
	virtio_gpu_register_device,
	virtio_gpu_init_driver,
	virtio_gpu_uninit_driver,
	virtio_gpu_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};

module_info* modules[] = {
	(module_info*)&sVirtioGpuDriver,
	(module_info*)&sVirtioGpuDevice,
	(module_info*)&gVirtioGpuRender,
	NULL
};

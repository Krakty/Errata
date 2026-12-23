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
#include <team.h>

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
		{
			InterruptsSpinLocker locker(info->poolLock);
			virtio_gpu_watch** link = &info->watches;
			while (*link != NULL) {
				virtio_gpu_watch* watch = *link;
				if (watch->timeline == timeline && watch->seqno <= (uint64)seqno) {
					*link = watch->next;
					watch->timeline = NULL;
					release_sem_etc(watch->ready, 1, B_DO_NOT_RESCHEDULE);
				} else
					link = &watch->next;
			}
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


/*!	The control queue's interrupt: finishes every request the device has
	answered. Runs in interrupt context.
*/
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


// Called with commandLock held.
static status_t
virtio_gpu_get_display_info(virtio_gpu_driver_info* info,
	virtio_gpu_resp_display_info& displayInfo)
{
	CALLED();
	struct virtio_gpu_ctrl_hdr hdr = {};

	hdr.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

	status_t status = virtio_gpu_send_cmd(info, &hdr, sizeof(hdr), &displayInfo, sizeof(displayInfo));
	if (status != B_OK)
		return status;

	if (displayInfo.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
		ERROR("failed getting display info\n");
		return B_ERROR;
	}

	return B_OK;
}


// A page of the framebuffer has room for framebufferWidth by
// framebufferHeight pixels. A desktop of another shape with no more pixels
// fits as well: three outputs side by side, or one that is very wide.
static bool
virtio_gpu_fits(virtio_gpu_driver_info* info, uint32 width, uint32 height)
{
	return width <= VIRTIO_GPU_MAX_MODE_EDGE
		&& height <= VIRTIO_GPU_MAX_MODE_EDGE
		&& (uint64)width * height
			<= (uint64)info->framebufferWidth * info->framebufferHeight;
}


// Called with commandLock held. Ignore disabled slots, including holes.
// An output that the framebuffer has no room for stays off; if that is
// the first one, it shows a smaller desktop instead, which the host scales.
static status_t
virtio_gpu_get_layout(virtio_gpu_driver_info* info, virtio_gpu_layout& layout)
{
	virtio_gpu_resp_display_info displayInfo = {};
	status_t status = virtio_gpu_get_display_info(info, displayInfo);
	if (status != B_OK)
		return status;

	memset(&layout, 0, sizeof(layout));
	for (uint32 i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
		if (!displayInfo.pmodes[i].enabled)
			continue;
		const virtio_gpu_rect& rect = displayInfo.pmodes[i].r;
		if (rect.width < 16 || rect.height < 16)
			return B_BAD_VALUE;
		uint32 width = rect.width;
		uint32 height = rect.height;
		// The device names any size: one beyond the longest edge is refused
		// before it is added, so the sum stays far from wrapping.
		if (width > VIRTIO_GPU_MAX_MODE_EDGE
			|| !virtio_gpu_fits(info, layout.width + width,
				max_c(layout.height, height))) {
			if (layout.width != 0) {
				ERROR("no room for output %" B_PRIu32 " (%" B_PRIu32 " x %"
					B_PRIu32 ") beside %" B_PRIu32 " x %" B_PRIu32 "\n", i,
					width, height, layout.width, layout.height);
				continue;
			}
			while (!virtio_gpu_fits(info, width, height)) {
				width = (uint32)((uint64)width * 7 / 8) & ~7;
				height = (uint32)((uint64)height * 7 / 8);
			}
			ERROR("output %" B_PRIu32 " wants %" B_PRIu32 " x %" B_PRIu32
				", shown as %" B_PRIu32 " x %" B_PRIu32 "\n", i, rect.width,
				rect.height, width, height);
			if (width < 16 || height < 16)
				return B_BAD_VALUE;
		}
		layout.widths[i] = width;
		layout.heights[i] = height;
		layout.width += width;
		layout.height = max_c(layout.height, height);
	}
	return layout.width >= 320 && layout.height >= 200 ? B_OK : B_BAD_VALUE;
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
	if (info->displayCopyArea >= 0) {
		// the copy follows the framebuffer, at framebufferSize
		int used = 0;
		while (used < 16 && entries[used].size != 0)
			used++;
		if (used == 16 || get_memory_map((void*)info->displayCopy,
				info->displayCopySize, entries + used, 16 - used) != B_OK) {
			ERROR("virtio_gpu_attach_backing: no room for the display copy\n");
			return B_ERROR;
		}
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
	uint32 width, uint32 height, uint32 x = 0)
{
	CALLED();
	struct virtio_gpu_set_scanout set_scanout = {};
	struct virtio_gpu_ctrl_hdr response = {};

	set_scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
	set_scanout.scanout_id = scanoutId;
	set_scanout.resource_id = resourceId;
	set_scanout.r.x = x;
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


/*!	Queues a transfer of \a rect, whose top left pixel is \a offset bytes into
	the framebuffer, to the resource. Doesn't wait: the device processes the
	control queue in order, so a later command's answer says it is done.
*/
static status_t
virtio_gpu_queue_transfer(virtio_gpu_driver_info* info, int resourceId,
	const display_update_rect& rect, uint64 offset)
{
	struct virtio_gpu_transfer_to_host_2d transferToHost = {};
	transferToHost.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
	transferToHost.resource_id = resourceId;
	transferToHost.r.x = rect.left;
	transferToHost.r.y = rect.top;
	transferToHost.r.width = rect.right - rect.left + 1;
	transferToHost.r.height = rect.bottom - rect.top + 1;
	transferToHost.offset = offset;

	return virtio_gpu_submit(info, &transferToHost, sizeof(transferToHost),
		NULL, 0, false, NULL, 0);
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


// Map each output to a disjoint rectangle of the completed resource.
// A user-selected desktop mode scales the host's suggested partition.
static status_t
virtio_gpu_set_heads(virtio_gpu_driver_info* info,
	const virtio_gpu_layout& previous, const virtio_gpu_layout& layout,
	uint32 resource, uint32 width, uint32 height, uint32 stride, bool blob)
{
	uint32 end = 0;
	uint32 x = 0;
	for (uint32 i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++) {
		if (layout.widths[i] == 0 || resource == 0) {
			if (previous.widths[i] != 0) {
				status_t status = virtio_gpu_set_scanout(info, i, 0, 0, 0);
				if (status != B_OK)
					return status;
			}
			continue;
		}

		end += layout.widths[i];
		uint32 right = end * width / layout.width;
		uint32 rows = layout.heights[i] * height / layout.height;
		status_t status;
		if (blob) {
			struct virtio_gpu_set_scanout_blob cmd = {};
			cmd.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT_BLOB;
			cmd.scanout_id = i;
			cmd.resource_id = resource;
			cmd.width = width;
			cmd.height = height;
			cmd.r.x = x;
			cmd.r.width = right - x;
			cmd.r.height = rows;
			cmd.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
			cmd.strides[0] = stride;
			virtio_gpu_ctrl_hdr response = {};
			status = virtio_gpu_submit(info, &cmd, sizeof(cmd), NULL, 0, false,
				&response, sizeof(response));
			if (status == B_OK)
				status = virtio_gpu_response_status(response);
		} else {
			status = virtio_gpu_set_scanout(info, i, resource, right - x,
				rows, x);
		}
		if (status != B_OK)
			return status;
		x = right;
	}
	return B_OK;
}


// SET_SCANOUT acts on one output at a time. A rejected later output
// must not leave an earlier one pointing at a page the caller will free.
static status_t
virtio_gpu_bind_heads(virtio_gpu_driver_info* info,
	const virtio_gpu_layout& layout, uint32 resource, uint32 width,
	uint32 height, uint32 stride = 0, bool blob = false)
{
	status_t status = virtio_gpu_set_heads(info, info->layout, layout,
		resource, width, height, stride, blob);
	if (status != B_OK && info->displayResourceId != 0 && resource != 0) {
		uint32 old = info->scanout != 0
			? info->scanout : info->displayResourceId;
		status_t restore = virtio_gpu_set_heads(info, layout, info->layout, old,
			info->displayWidth, info->displayHeight, info->scanoutStride,
			info->scanout != 0 && info->scanoutBlob);
		if (restore != B_OK)
			ERROR("cannot restore scanouts: %s\n", strerror(restore));
	}
	return status;
}


// commandLock serializes scanout changes with mode changes and the
// framebuffer update thread. Only completed render targets reach here.
status_t
virtio_gpu_present(virtio_gpu_driver_info* info, uint32 handle, uint32 stride,
	bool blob)
{
	uint32 width = info->displayWidth;
	uint32 height = info->displayHeight;
	if (handle == 0) {
		if (info->scanout == 0)
			return B_OK;

		// Back to the framebuffer. The render target may be freed as soon
		// as this returns, so no output is put back on it when a command
		// fails, and the update thread shows the framebuffer from here on
		// whatever the host said: a command it didn't answer in time is
		// still queued, and is done when the host gets to it.
		status_t status = virtio_gpu_set_heads(info, info->layout,
			info->layout, info->displayResourceId, width, height, 0, false);
		if (status != B_OK) {
			ERROR("back to the framebuffer from resource %" B_PRIu32 ": %s\n",
				info->scanout, strerror(status));
		}
		info->scanout = 0;
		info->scanoutStride = 0;
		info->scanoutBlob = false;
		// the host's copy of the framebuffer is as old as the last update
		// before the render target took over
		info->displayCopyValid = false;
		return status;
	}

	status_t status = virtio_gpu_bind_heads(info, info->layout, handle, width,
		height, stride, blob);
	if (status != B_OK)
		return status;
	info->scanout = handle;
	info->scanoutStride = stride;
	info->scanoutBlob = blob;

	struct virtio_gpu_resource_flush flush = {};
	flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
	flush.resource_id = handle;
	flush.r.width = width;
	flush.r.height = height;
	return virtio_gpu_submit(info, &flush, sizeof(flush), NULL, 0, false, NULL, 0);
}


void
virtio_gpu_drop_scanout(virtio_gpu_driver_info* info, uint32 handle)
{
	MutexLocker locker(&info->commandLock);
	if (info->scanout == handle)
		virtio_gpu_present(info, 0, 0, false);
}


// the pace of automatic updates, when no client gives its own
static const bigtime_t kAutomaticInterval = 20000;


/*!	Records for the accelerant's present feedback that the host has shown an
	update: when, the how manyth, and the pace updates are shown at. Only
	the update thread calls this, so the generation count has one writer;
	it is odd while the values change.
*/
static void
virtio_gpu_note_present(virtio_gpu_driver_info* info, bool explicitUpdates)
{
	virtio_gpu_shared_info* shared = info->sharedInfo;
	const bigtime_t flipTime = system_time();
	atomic_add(&shared->present_gen, 1);
	shared->present_sequence++;
	shared->present_time = flipTime;
	shared->refresh_interval = explicitUpdates
		? info->frameInterval : kAutomaticInterval;
	atomic_add(&shared->present_gen, 1);
}


/*!	Tells whoever waits for the retrace that the display shows the last
	update, and that the next one may be drawn. Never more than one release
	is pending, like a vertical blank that is either due or not.
*/
static void
virtio_gpu_release_retrace(virtio_gpu_driver_info* info)
{
	// everyone waiting gets it, and the next one to ask
	int32 count;
	if (info->retraceSem >= 0 && get_sem_count(info->retraceSem, &count) == B_OK
		&& count < 1) {
		release_sem_etc(info->retraceSem, 1 - count, B_DO_NOT_RESCHEDULE);
	}
}


/*!	Tells whoever waits to queue an update for another page that the
	framebuffer isn't read anymore.
*/
static void
virtio_gpu_pages_read(virtio_gpu_driver_info* info)
{
	InterruptsSpinLocker locker(info->updateLock);
	if (info->readPage < 0 && atomic_get(&info->sharedInfo->copy_exclusive) == 0)
		return;
	info->readPage = -1;
	atomic_set(&info->sharedInfo->copy_exclusive, 0);
	locker.Unlock();
	info->readCondition.NotifyAll();
}


static void virtio_gpu_take_damage_locked(virtio_gpu_driver_info* info);


/*!	Copies a rectangle of \a page of the framebuffer to the display copy,
	and adds it to \a bounds. Until the display copy is valid, the whole
	page goes. Returns \c false, and leaves the display copy invalid, if
	the framebuffer couldn't be read. Called with the command lock held.
*/
static bool
virtio_gpu_copy_to_display_copy(virtio_gpu_driver_info* info, uint32 page,
	display_update_rect rect, display_update_rect& bounds)
{
	const int32 width = info->displayWidth;
	const int32 height = info->displayHeight;
	const uint64 stride = (uint64)width * 4;
	const uint64 pageSize = stride * height;
	rect.left = max_c(rect.left, 0);
	rect.top = max_c(rect.top, 0);
	rect.right = min_c(rect.right, width - 1);
	rect.bottom = min_c(rect.bottom, height - 1);
	if (rect.left > rect.right || rect.top > rect.bottom
		|| page >= info->pageCount) {
		return true;
	}
	if (!info->displayCopyValid) {
		// The resource got whole pages until now: it starts over with
		// this one, as it would have.
		rect.left = rect.top = 0;
		rect.right = width - 1;
		rect.bottom = height - 1;
	}

	// The framebuffer is mapped for app_server, too: with SMAP the kernel
	// only reads it the way it reads user memory.
	const uint8* source = (const uint8*)info->framebuffer + page * pageSize
		+ rect.top * stride + rect.left * 4;
	uint8* target = (uint8*)info->displayCopy + rect.top * stride
		+ rect.left * 4;
	const size_t bytes = (rect.right - rect.left + 1) * 4;
	for (int32 y = rect.top; y <= rect.bottom; y++) {
		if (user_memcpy(target, source, bytes) != B_OK) {
			info->displayCopyValid = false;
			return false;
		}
		source += stride;
		target += stride;
	}
	info->displayCopyValid = true;

	bounds.left = min_c(bounds.left, rect.left);
	bounds.top = min_c(bounds.top, rect.top);
	bounds.right = max_c(bounds.right, rect.right);
	bounds.bottom = max_c(bounds.bottom, rect.bottom);
	return true;
}


static bool
virtio_gpu_rects_intersect(const display_update_rect& a,
	const display_update_rect& b)
{
	return a.left <= b.right && b.left <= a.right && a.top <= b.bottom
		&& b.top <= a.bottom;
}


/*!	Makes the display copy of \a page whole again after the \a count
	\a copied rectangles were copied to it while drawing went on: drawing
	started since \a drawStarts, or still going on, may be half there.
	Drawing waits while what it drew over the copy is copied again, and
	drawing that went on is done by then: the client gives what it drew
	before it ends drawing. That's a small part of the copy, mostly, and is
	over in a moment. What was drawn elsewhere is the start of the next
	change, which waits for the rest of it as before.
	That's for drawing that goes on all the time. A change that came after
	a pause, as the next step of a window moving, may be drawn in a few
	steps: rather than show part of it, the copy waits for all of it, and
	sets copyPostponed.
	Returns \c false if drawing didn't end within a refresh, a new change
	came, or another page is shown now: the copy is then made again.
	Called by the update thread with the command lock held; the caller
	ends exclusive copying with virtio_gpu_pages_read().
*/
static bool
virtio_gpu_copy_drawn(virtio_gpu_driver_info* info, uint32 page,
	uint32 drawStarts, const virtio_gpu_pending_update* copied, uint32 count,
	display_update_rect& bounds)
{
	InterruptsSpinLocker locker(info->updateLock);
	virtio_gpu_shared_info* shared = info->sharedInfo;
	if (atomic_get(&shared->page_drawers) <= 0
		&& (uint32)atomic_get(&shared->draw_starts) == drawStarts) {
		return true;
	}

	// The client may begin drawing as the flag is set: either it sees the
	// flag and waits, or this sees it drawing and waits for it to end.
	atomic_get_and_set(&shared->copy_exclusive, 1);
	const bigtime_t timeout = system_time() + info->frameInterval;
	while (atomic_get(&shared->page_drawers) > 0
		&& info->explicitOwner != NULL && info->updateThreadRunning) {
		ConditionVariableEntry entry;
		info->drawersCondition.Add(&entry);
		atomic_get_and_set(&shared->drawers_awaited, 1);
		if (atomic_get(&shared->page_drawers) <= 0)
			break;
		locker.Unlock();
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, timeout);
		locker.Lock();
		if (status == B_TIMED_OUT)
			break;
	}
	atomic_set(&shared->drawers_awaited, 0);

	virtio_gpu_take_damage_locked(info);
	if (atomic_get(&shared->page_drawers) > 0 || info->explicitOwner == NULL
		|| info->shownPage != page || info->pendingFlip) {
		return false;
	}
	if (info->pendingCount > 0
		&& info->firstPending > info->copiedUntil + info->frameInterval / 4) {
		info->copyPostponed = true;
		return false;
	}
	uint32 drawn = 0;
	uint32 kept = 0;
	for (uint32 i = 0; i < info->pendingCount; i++) {
		const virtio_gpu_pending_update& update = info->pendingUpdates[i];
		bool over = false;
		for (uint32 j = 0; j < count && !over; j++)
			over = virtio_gpu_rects_intersect(update.rect, copied[j].rect);
		if (over)
			info->drawnUpdates[drawn++] = update;
		else
			info->pendingUpdates[kept++] = update;
	}
	info->pendingCount = kept;
	locker.Unlock();

	for (uint32 i = 0; i < drawn; i++) {
		if (!virtio_gpu_copy_to_display_copy(info, page,
				info->drawnUpdates[i].rect, bounds)) {
			return false;
		}
	}
	return true;
}


/*!	Copies \a count rectangles of the framebuffer, each from its page, to the
	display resource and flushes them to the screen, in one go: the display
	shows all of them, or none yet. Returns once the device has done so, which
	means it has read the pages, too. Called by the update thread.

	With \a drawStarts, the copy is only shown if nobody drew on the page
	while it was made: \a drawStarts is what draw_starts was before,
	and nobody may have been drawing then. Returns \c false if somebody
	did; the display is left as it was.

	With \a mirror, the rectangles are copied to the display copy first and
	go to the device from there, in a single transfer: the device may read
	the framebuffer later than it is told to, when the client draws there
	again, and a display may show the resource between two transfers.
*/
static bool
virtio_gpu_show_updates(virtio_gpu_driver_info* info,
	const virtio_gpu_pending_update* updates, uint32 count, bool mirror,
	const uint32* drawStarts = NULL)
{
	// with a display copy asked for, the updates are a client's own
	const bool explicitUpdates = mirror;
	MutexLocker commandLocker(&info->commandLock);
	if (info->displayResourceId == 0 || info->scanout != 0)
		return true;

	const int32 width = info->displayWidth;
	const int32 height = info->displayHeight;
	const uint64 stride = (uint64)width * 4;
	const uint64 pageSize = stride * height;
	if (mirror && (info->displayCopyArea < 0
			|| pageSize > info->displayCopySize)) {
		mirror = false;
	}
	if (!mirror)
		info->displayCopyValid = false;
	const bool copyWasValid = info->displayCopyValid;

	display_update_rect bounds = { width, height, -1, -1 };
	for (uint32 i = 0; i < count; i++) {
		if (mirror) {
			if (!virtio_gpu_copy_to_display_copy(info, updates[i].page,
					updates[i].rect, bounds)) {
				// Never transfer a partially staged frame.
				virtio_gpu_pages_read(info);
				return true;
			}
			continue;
		}

		display_update_rect rect = updates[i].rect;
		rect.left = max_c(rect.left, 0);
		rect.top = max_c(rect.top, 0);
		rect.right = min_c(rect.right, width - 1);
		rect.bottom = min_c(rect.bottom, height - 1);
		if (rect.left > rect.right || rect.top > rect.bottom
			|| updates[i].page >= info->pageCount) {
			continue;
		}
		const uint64 offset = (uint64)updates[i].page * pageSize
			+ rect.top * stride + rect.left * 4;
		if (virtio_gpu_queue_transfer(info, info->displayResourceId,
				rect, offset) != B_OK) {
			continue;
		}
		bounds.left = min_c(bounds.left, rect.left);
		bounds.top = min_c(bounds.top, rect.top);
		bounds.right = max_c(bounds.right, rect.right);
		bounds.bottom = max_c(bounds.bottom, rect.bottom);
	}
	// Until the display copy was valid, all of the page was copied.
	virtio_gpu_pending_update wholePage;
	wholePage.page = count > 0 ? updates[0].page : 0;
	wholePage.rect.left = 0;
	wholePage.rect.top = 0;
	wholePage.rect.right = width - 1;
	wholePage.rect.bottom = height - 1;
	if (mirror && drawStarts != NULL && count > 0
		&& !virtio_gpu_copy_drawn(info, updates[0].page, *drawStarts,
			copyWasValid ? updates : &wholePage, copyWasValid ? count : 1,
			bounds)) {
		// Some of the copy may be half drawn. The device hasn't got any of
		// it: the next copy redoes it, all of it if it was the whole page,
		// or if the framebuffer couldn't be read.
		virtio_gpu_pages_read(info);
		info->displayCopyValid = copyWasValid && info->displayCopyValid;
		return false;
	}
	// The device reads the copy from here on: the client may draw on any
	// page again while the display is busy with this update.
	if (mirror)
		virtio_gpu_pages_read(info);
	if (mirror && bounds.left <= bounds.right
		&& virtio_gpu_queue_transfer(info, info->displayResourceId, bounds,
			info->framebufferSize + bounds.top * stride + bounds.left * 4)
				!= B_OK) {
		return true;
	}
	if (bounds.left > bounds.right)
		return true;

	// The flush's answer comes after the transfers'. Waiting for it with
	// the lock held would keep everyone else off the device while a display
	// that is still drawing the frame before holds the queue up.
	struct virtio_gpu_resource_flush resourceFlush = {};
	resourceFlush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
	resourceFlush.resource_id = info->displayResourceId;
	resourceFlush.r.x = bounds.left;
	resourceFlush.r.y = bounds.top;
	resourceFlush.r.width = bounds.right - bounds.left + 1;
	resourceFlush.r.height = bounds.bottom - bounds.top + 1;

	virtio_gpu_timeline* timeline = &info->displayTimeline;
	uint64 seqno = ++timeline->submitted;
	if (virtio_gpu_submit(info, &resourceFlush, sizeof(resourceFlush), NULL,
			0, false, NULL, 0, timeline, seqno) != B_OK) {
		return true;
	}
	commandLocker.Unlock();

	bigtime_t timeout = system_time() + 1000000;
	while (!virtio_gpu_timeline_signalled(timeline, seqno)) {
		ConditionVariableEntry entry;
		info->fenceCondition.Add(&entry);
		if (virtio_gpu_timeline_signalled(timeline, seqno))
			break;
		if (entry.Wait(B_ABSOLUTE_TIMEOUT, timeout) == B_TIMED_OUT) {
			ERROR("display update not done after 1 s\n");
			return true;
		}
	}
	// the host answered the flush: the update is on the display
	virtio_gpu_note_present(info, explicitUpdates);
	return true;
}


/*!	Adds rectangles of the page shown now to the queue. A rectangle that
	one already queued covers is left out, and those it covers go: a client
	that draws the same area again and again has it copied once. Too many
	are merged into what they cover together. Called with the update lock
	held.
*/
static void
virtio_gpu_add_pending_locked(virtio_gpu_driver_info* info,
	const display_update_rect* rects, uint32 count, size_t rectStride)
{
	for (uint32 i = 0; i < count; i++) {
		const display_update_rect& rect = *(const display_update_rect*)
			((const uint8*)rects + i * rectStride);
		if (rect.left > rect.right || rect.top > rect.bottom)
			continue;

		bool covered = false;
		uint32 kept = 0;
		for (uint32 j = 0; j < info->pendingCount; j++) {
			const display_update_rect& queued = info->pendingUpdates[j].rect;
			if (queued.left <= rect.left && queued.top <= rect.top
				&& queued.right >= rect.right && queued.bottom >= rect.bottom) {
				covered = true;
				break;
			}
		}
		if (covered)
			continue;
		for (uint32 j = 0; j < info->pendingCount; j++) {
			const display_update_rect& queued = info->pendingUpdates[j].rect;
			if (rect.left <= queued.left && rect.top <= queued.top
				&& rect.right >= queued.right && rect.bottom >= queued.bottom) {
				continue;
			}
			info->pendingUpdates[kept++] = info->pendingUpdates[j];
		}
		info->pendingCount = kept;

		if (info->pendingCount == VIRTIO_GPU_MAX_PENDING_UPDATES) {
			// Too many: what they cover together goes as one.
			display_update_rect bounds = rect;
			for (uint32 j = 0; j < info->pendingCount; j++) {
				const display_update_rect& queued
					= info->pendingUpdates[j].rect;
				bounds.left = min_c(bounds.left, queued.left);
				bounds.top = min_c(bounds.top, queued.top);
				bounds.right = max_c(bounds.right, queued.right);
				bounds.bottom = max_c(bounds.bottom, queued.bottom);
			}
			info->pendingUpdates[0].rect = bounds;
			info->pendingCount = 1;
		} else
			info->pendingUpdates[info->pendingCount++].rect = rect;
	}
	for (uint32 i = 0; i < info->pendingCount; i++)
		info->pendingUpdates[i].page = info->shownPage;
}


/*!	The page updates are for, as the client sees it too. Called with the
	update lock held.
*/
static void
virtio_gpu_set_shown_page_locked(virtio_gpu_driver_info* info, int32 page)
{
	info->shownPage = page;
	if (info->sharedInfo != NULL)
		atomic_set(&info->sharedInfo->shown_page, page);
}


/*!	Empties the damage ring the client shares with the driver, and lets
	it start over. Called with the update lock held, while nobody gives
	updates through it.
*/
static void
virtio_gpu_reset_damage_locked(virtio_gpu_driver_info* info)
{
	virtio_gpu_shared_info* shared = info->sharedInfo;
	info->damageTail = 0;
	if (shared == NULL)
		return;
	for (int32 i = 0; i < VIRTIO_GPU_DAMAGE_SLOTS; i++)
		atomic_set(&shared->damage[i].sequence, i);
	atomic_set(&shared->damage_head, 0);
	atomic_set(&shared->damage_idle, 0);
}


/*!	Queues the whole updates the client wrote to the shared damage ring,
	as if it had given them with VIRTIO_GPU_UPDATE_DISPLAY: an update whose
	rectangles aren't all written yet stays there until they are, so the
	display never shows part of one. Called with the update lock held.
*/
static void
virtio_gpu_take_damage_locked(virtio_gpu_driver_info* info)
{
	virtio_gpu_shared_info* shared = info->sharedInfo;
	if (shared == NULL || info->explicitOwner == NULL)
		return;

	const uint32 mask = VIRTIO_GPU_DAMAGE_SLOTS - 1;
	const uint32 tail = info->damageTail;
	uint32 end = tail;
	for (uint32 position = tail; position - tail < VIRTIO_GPU_DAMAGE_SLOTS;
			position++) {
		virtio_gpu_damage_slot& slot = shared->damage[position & mask];
		if ((uint32)atomic_get(&slot.sequence) != position + 1)
			break;
		if (slot.last != 0)
			end = position + 1;
	}
	if (end == tail)
		return;

	for (uint32 position = tail; position != end; position++) {
		virtio_gpu_damage_slot& slot = shared->damage[position & mask];
		// The client may write the slot any time: everything is read once.
		const uint32 page = slot.page;
		const bigtime_t time = slot.time;
		const display_update_rect rect = slot.rect;
		atomic_set(&slot.sequence,
			(int32)(position + VIRTIO_GPU_DAMAGE_SLOTS));
		if (page >= info->pageCount)
			continue;

		if (info->pendingCount == 0) {
			info->firstPending = time;
			info->pendingFlip = false;
		}
		if (page != info->shownPage) {
			info->pendingFlip = true;
			virtio_gpu_set_shown_page_locked(info, page);
		}
		if (time > info->lastPending)
			info->lastPending = time;
		virtio_gpu_add_pending_locked(info, &rect, 1,
			sizeof(display_update_rect));
	}
	info->damageTail = end;
}


/*!	Puts updates the update thread took back in the queue, for the page
	shown now. Called with the update lock held.
*/
static void
virtio_gpu_requeue_updates_locked(virtio_gpu_driver_info* info,
	const virtio_gpu_pending_update* updates, uint32 count, bool flip)
{
	if (info->pendingCount == 0) {
		info->firstPending = system_time();
		info->pendingFlip = flip;
	} else if (flip)
		info->pendingFlip = true;

	virtio_gpu_add_pending_locked(info, &updates[0].rect, count,
		sizeof(virtio_gpu_pending_update));
}


/*!	Copies the framebuffer to the display. Without explicit updates it copies
	all of the shown page every 20 ms, whatever is being drawn there. With
	them, it copies what it is given as soon as it is given, but not more
	often than the display refreshes; what comes in meanwhile is merged into
	the next copy.
*/
static status_t
virtio_update_thread(void *arg)
{
	virtio_gpu_driver_info* info = (virtio_gpu_driver_info*)arg;
	virtio_gpu_pending_update* updates = (virtio_gpu_pending_update*)malloc(
		sizeof(virtio_gpu_pending_update) * VIRTIO_GPU_MAX_PENDING_UPDATES);
	if (updates == NULL)
		return B_NO_MEMORY;
	// automatic copies are left out while app_server reports all it draws
	// and reported nothing
	virtio_gpu_damage_state damage
		= { atomic_get(&info->sharedInfo->damage_sequence), false };
	// Present feedback names the pace of automatic updates until the first
	// update is shown; see virtio_gpu_note_present().
	info->sharedInfo->refresh_interval = kAutomaticInterval;

	bigtime_t lastUpdate = 0;
	bigtime_t lastFlip = 0;
	bigtime_t lastShown = 0;
	int32 redone = 0;
	while (info->updateThreadRunning) {
		InterruptsSpinLocker locker(info->updateLock);
		if (info->explicitOwner == NULL) {
			virtio_gpu_pending_update update;
			update.page = info->shownPage;
			update.rect.left = 0;
			update.rect.top = 0;
			update.rect.right = info->displayWidth - 1;
			update.rect.bottom = info->displayHeight - 1;
			info->pendingCount = 0;
			locker.Unlock();

			bigtime_t start = system_time();
			virtio_gpu_shared_info* shared = info->sharedInfo;
			if (virtio_gpu_should_refresh(
					atomic_get(&shared->damage_reporting) != 0,
					atomic_get(&shared->damage_sequence), &damage)) {
				virtio_gpu_show_updates(info, &update, 1, false);
			}
			virtio_gpu_release_retrace(info);
			bigtime_t delay = system_time() - start;
			if (delay < kAutomaticInterval)
				snooze(kAutomaticInterval - delay);
			continue;
		}

		virtio_gpu_take_damage_locked(info);
		if (info->pendingCount == 0) {
			// Nothing to show: the display stays as it is, and the next
			// update may come at any time, as after a vertical blank.
			// The client wakes this for one it gives in the damage ring
			// once it sees damage_idle; one it gave before is seen here.
			ConditionVariableEntry entry;
			info->updateCondition.Add(&entry);
			atomic_get_and_set(&info->sharedInfo->damage_idle, 1);
			virtio_gpu_take_damage_locked(info);
			if (info->pendingCount > 0) {
				atomic_set(&info->sharedInfo->damage_idle, 0);
				continue;
			}
			locker.Unlock();
			virtio_gpu_release_retrace(info);
			entry.Wait(B_RELATIVE_TIMEOUT, 100000);
			atomic_set(&info->sharedInfo->damage_idle, 0);
			continue;
		}

		// What comes within a refresh after the last update goes with the
		// next one. An update rarely comes alone: drawing one change, as
		// moving a window, takes a few of them, close together. They are
		// gathered until none has come for a little while, but for no more
		// than a refresh, so that the display doesn't show the change half
		// done until the next update. That holds after a slow display has
		// shown the last update, too: what came while it did may still be
		// coming.
		// A client that flips pages gives whole frames, at most one a
		// refresh, which go at once: what it drew on the shown page in
		// between, as the cursor, doesn't hold its next frame up.
		const bool flip = info->pendingFlip;
		bigtime_t due;
		if (flip)
			due = lastFlip + info->frameInterval;
		else {
			due = max_c(lastUpdate + info->frameInterval,
				min_c(info->lastPending + info->frameInterval / 4,
					max_c(info->firstPending, lastShown)
						+ info->frameInterval));
		}
		if (redone == 0 && system_time() < due) {
			locker.Unlock();
			snooze_until(due, B_SYSTEM_TIMEBASE);
			continue;
		}

		// What is being drawn on the shown page right now is only half
		// there: the copy waits for it, a refresh at most. That catches a
		// client that draws on the page it shows, as app_server does
		// without a compositor.
		// The client counts its drawing itself, and only wakes this
		// thread when it ends while drawers_awaited says it waits.
		virtio_gpu_shared_info* shared = info->sharedInfo;
		// Drawing that lasts longer goes on while the copy is made, and the
		// copy is shown only if what was drawn meanwhile can be copied again
		// once that drawing ended; otherwise it is made again.
		bigtime_t drawnBy = system_time() + info->frameInterval;
		while (atomic_get(&shared->page_drawers) > 0
			&& info->explicitOwner != NULL && info->updateThreadRunning) {
			ConditionVariableEntry entry;
			info->drawersCondition.Add(&entry);
			atomic_get_and_set(&shared->drawers_awaited, 1);
			if (atomic_get(&shared->page_drawers) <= 0)
				break;
			locker.Unlock();
			status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, drawnBy);
			locker.Lock();
			if (status == B_TIMED_OUT)
				break;
		}
		atomic_set(&shared->drawers_awaited, 0);

		// Always defer a flip if the shown page is still being drawn.
		if (flip && atomic_get(&info->sharedInfo->page_drawers) > 0)
			continue;

		// Everything is copied from the newest page. What an older update
		// queued is up to date there too: a client that flips draws each
		// page again where the one before it changed.
		virtio_gpu_take_damage_locked(info);
		const int32 page = info->shownPage;
		const uint32 count = info->pendingCount;
		memcpy(updates, info->pendingUpdates,
			sizeof(virtio_gpu_pending_update) * count);
		for (uint32 i = 0; i < count; i++)
			updates[i].page = page;
		info->pendingCount = 0;
		info->readPage = page;
		info->copiedUntil = info->lastPending;
		info->copyPostponed = false;
		// Drawing that starts from here on changes draw_starts. A copy
		// begun while somebody still draws is never taken as one nobody
		// drew on, even if no drawing starts after it: as if one had.
		uint32 drawStarts = atomic_get(&shared->draw_starts);
		const bool drawnOn = atomic_get(&shared->page_drawers) > 0;
		if (drawnOn)
			drawStarts--;
		// A copy is made while drawing goes on, and what was drawn
		// meanwhile is copied again while drawing waits. If that fails, as
		// when drawing doesn't end within a refresh, the next copy keeps
		// drawing from starting until it is made: once a refresh at most,
		// and only for as long as the copy takes. Nobody draws as it
		// starts, so nobody waits for a drawer that waits for it.
		// The client may begin drawing as the flag is set: either it sees
		// the flag and waits, or this sees it drawing and doesn't wait.
		bool exclusive = redone > 0 && !drawnOn;
		bool exclusiveAbandoned = false;
		if (exclusive) {
			atomic_get_and_set(&shared->copy_exclusive, 1);
			if (atomic_get(&shared->page_drawers) > 0) {
				atomic_set(&shared->copy_exclusive, 0);
				exclusive = false;
				exclusiveAbandoned = true;
			}
		}
		locker.Unlock();
		if (exclusiveAbandoned)
			info->readCondition.NotifyAll();

		const bigtime_t start = system_time();
		if (!virtio_gpu_show_updates(info, updates, count, true,
				exclusive ? NULL : &drawStarts)) {
			locker.Lock();
			virtio_gpu_requeue_updates_locked(info, updates, count, flip);
			const bool postponed = info->copyPostponed;
			locker.Unlock();
			// A copy that waits for a new change is made with it, when
			// it is due; any other is made again at once.
			if (!postponed)
				redone++;
			continue;
		}
		redone = 0;
		lastUpdate = start;
		if (flip)
			lastFlip = lastUpdate;
		lastShown = system_time();

		virtio_gpu_pages_read(info);
		virtio_gpu_release_retrace(info);
	}

	free(updates);
	return B_OK;
}


/*!	Queues \a count rectangles of \a page for the update thread, which
	shows them as soon as it may. Too many are merged into what they cover
	together.
*/
static status_t
virtio_gpu_queue_updates(virtio_gpu_driver_info* info, uint32 page,
	const display_update_rect* rects, uint32 count)
{
	InterruptsSpinLocker locker(info->updateLock);
	if (page >= info->pageCount)
		return B_BAD_VALUE;

	// The client draws its next frame to another page as soon as this
	// returns. If the device is still being given that page, it would get
	// some of the next frame with this one: the client waits until it has
	// all of it. That's what keeps a client that doesn't wait for the
	// retrace, or gives up waiting, from tearing the display.
	bigtime_t timeout = system_time() + 1000000;
	while (info->readPage >= 0 && info->readPage != (int32)page
		&& info->explicitOwner != NULL) {
		ConditionVariableEntry entry;
		info->readCondition.Add(&entry);
		locker.Unlock();
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT,
			timeout);
		locker.Lock();
		if (status == B_TIMED_OUT || status == B_INTERRUPTED)
			break;
	}

	// The thread only waits for the first update: it takes the ones that
	// come after it along.
	virtio_gpu_take_damage_locked(info);
	const bool first = info->pendingCount == 0;
	if (first) {
		info->firstPending = system_time();
		info->pendingFlip = false;
	}
	if (page != info->shownPage)
		info->pendingFlip = true;
	virtio_gpu_set_shown_page_locked(info, page);
	info->lastPending = system_time();
	virtio_gpu_add_pending_locked(info, rects, count,
		sizeof(display_update_rect));
	locker.Unlock();

	if (first)
		info->updateCondition.NotifyAll();
	return B_OK;
}


/*!	The client starts or stops drawing on the page that is shown. The
	update thread doesn't copy from the framebuffer while it does. The client
	only waits for a copy that it drew on before: that one is made again,
	and drawing waits for it.
	The client counts its drawing in the shared info itself, and only calls
	this to wait for such a copy, or to wake the update thread when it waits
	for drawing to end: drawing on every change shouldn't cost a call into
	the kernel.
*/
static status_t
virtio_gpu_set_page_drawing(virtio_gpu_driver_info* info,
	virtio_gpu_handle* handle, uint32 drawing)
{
	InterruptsSpinLocker locker(info->updateLock);
	if (info->explicitOwner != handle)
		return B_NOT_ALLOWED;

	virtio_gpu_shared_info* shared = info->sharedInfo;
	if (drawing == VIRTIO_GPU_DRAWING_ENDED) {
		locker.Unlock();
		info->drawersCondition.NotifyAll();
		return B_OK;
	}
	if (drawing == VIRTIO_GPU_DRAWING_ENDS) {
		const int32 drawers = atomic_add(&shared->page_drawers, -1);
		if (drawers <= 0)
			atomic_add(&shared->page_drawers, 1);
		else if (drawers == 1) {
			locker.Unlock();
			info->drawersCondition.NotifyAll();
		}
		return B_OK;
	}
	if (drawing != VIRTIO_GPU_DRAWING_BEGINS)
		return B_BAD_VALUE;

	bigtime_t timeout = system_time() + 100000;
	while (atomic_get(&shared->copy_exclusive) != 0
		&& info->explicitOwner == handle) {
		ConditionVariableEntry entry;
		info->readCondition.Add(&entry);
		locker.Unlock();
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT,
			timeout);
		locker.Lock();
		if (status == B_TIMED_OUT || status == B_INTERRUPTED)
			break;
	}
	atomic_add(&shared->page_drawers, 1);
	atomic_add(&shared->draw_starts, 1);
	return B_OK;
}


/*!	Switches between automatic and explicit updates. Explicit updates belong
	to the handle that asked for them, and end with it.
*/
static status_t
virtio_gpu_set_display_updates(virtio_gpu_driver_info* info,
	virtio_gpu_handle* handle, uint32 mode)
{
	InterruptsSpinLocker locker(info->updateLock);
	if (mode == B_DISPLAY_UPDATES_EXPLICIT) {
		if (info->explicitOwner != NULL && info->explicitOwner != handle)
			return B_BUSY;
		if (info->explicitOwner == NULL)
			virtio_gpu_reset_damage_locked(info);
		info->explicitOwner = handle;
	} else if (mode == B_DISPLAY_UPDATES_AUTOMATIC) {
		if (info->explicitOwner != NULL && info->explicitOwner != handle)
			return B_NOT_ALLOWED;
		info->explicitOwner = NULL;
		atomic_set(&info->sharedInfo->page_drawers, 0);
		atomic_set(&info->sharedInfo->copy_exclusive, 0);
	} else
		return B_BAD_VALUE;
	locker.Unlock();

	info->updateCondition.NotifyAll();
	info->drawersCondition.NotifyAll();
	info->readCondition.NotifyAll();
	return B_OK;
}


status_t
virtio_gpu_set_display_mode(virtio_gpu_driver_info* info, display_mode *mode)
{
	CALLED();

	// The display shows a page of the mode's height, from its timing; a
	// mode that is higher than that has room for more pages, which a client
	// flips between with explicit updates.
	const uint32 width = mode->virtual_width;
	uint32 height = mode->timing.v_display;
	if (height == 0 || height > mode->virtual_height)
		height = mode->virtual_height;

	// every resource is backed by the one framebuffer area, so a mode must
	// fit into it (the host would otherwise read past its end)
	if (width == 0 || height == 0 || !virtio_gpu_fits(info, width, height)
		|| (uint64)width * mode->virtual_height * 4 > info->framebufferSize) {
		ERROR("set_display_mode: %" B_PRIu16 " x %" B_PRIu16 " does not fit the "
			"%" B_PRIuSIZE " byte framebuffer\n", mode->virtual_width,
			mode->virtual_height, info->framebufferSize);
		return B_BAD_VALUE;
	}

	// Switch without ever leaving the display without a valid resource: set
	// up the new resource and show it first, and only then release the old
	// one. Until the new resource is on screen any failure only undoes the
	// new one, so the current mode stays exactly as it was.
	const int oldResourceId = info->displayResourceId;
	const int newResourceId = oldResourceId + 1;

	TRACE("virtio_gpu_set_display_mode %" B_PRIu32 " %" B_PRIu32 ", %"
		B_PRIu16 " rows\n", width, height, mode->virtual_height);

	virtio_gpu_layout layout;
	status_t status = virtio_gpu_get_layout(info, layout);
	if (status != B_OK)
		return status;
	status = virtio_gpu_create_2d(info, newResourceId, width, height);
	if (status == B_TIMED_OUT) {
		// The command is still queued: a host that gets to it after all
		// creates the resource, and the next mode change, which uses the
		// same id, would fail for good. Queue its release behind it.
		goto err1;
	}
	if (status != B_OK)
		return status;

	status = virtio_gpu_attach_backing(info, newResourceId);
	if (status != B_OK)
		goto err1;

	// the new resource's content, before it is shown
	status = virtio_gpu_transfer_to_host_2d(info, newResourceId, width, height);
	if (status != B_OK)
		goto err2;

	status = virtio_gpu_bind_heads(info, layout, newResourceId, width, height);
	if (status != B_OK)
		goto err2;
	info->layout = layout;

	// the new mode is on screen: from here on there is no going back
	{
		bigtime_t interval = 16667;
		const display_timing& timing = mode->timing;
		if (timing.pixel_clock > 0 && timing.h_total > 0
			&& timing.v_total > 0) {
			interval = (bigtime_t)timing.h_total * timing.v_total * 1000
				/ timing.pixel_clock;
			interval = max_c(4000, min_c(interval, 50000));
		}

		InterruptsSpinLocker locker(info->updateLock);
		info->scanout = 0;
		info->displayResourceId = newResourceId;
		info->displayWidth = width;
		info->displayHeight = height;
		info->displayCopyValid = false;
		info->pageCount = mode->virtual_height / height;
		virtio_gpu_set_shown_page_locked(info, 0);
		info->frameInterval = interval;
		info->pendingCount = 0;
	}
	{
		virtio_gpu_shared_info& sharedInfo = *info->sharedInfo;
		sharedInfo.frame_buffer_area = info->framebufferArea;
		sharedInfo.frame_buffer = (uint8*)info->framebuffer;
		sharedInfo.bytes_per_row = width * 4;
		sharedInfo.current_mode.virtual_width = width;
		sharedInfo.current_mode.virtual_height = mode->virtual_height;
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
		info->updateCondition.NotifyAll();
		status_t result;
		wait_for_thread(info->updateThread, &result);
		info->updateThread = -1;
		info->readPage = -1;
		info->readCondition.NotifyAll();
	}
	info->explicitOwner = NULL;
	if (info->sharedInfo != NULL) {
		atomic_set(&info->sharedInfo->page_drawers, 0);
		atomic_set(&info->sharedInfo->copy_exclusive, 0);
	}
	info->drawersCondition.NotifyAll();
	if (info->retraceSem >= 0) {
		delete_sem(info->retraceSem);
		info->retraceSem = -1;
	}

	// a display update the device has not answered yet still counts
	while (atomic_get(&info->displayTimeline.pending) > 0) {
		ConditionVariableEntry entry;
		info->fenceCondition.Add(&entry);
		if (atomic_get(&info->displayTimeline.pending) == 0)
			break;
		entry.Wait(B_RELATIVE_TIMEOUT, 100000);
	}

	if (info->displayResourceId > 0) {
		MutexLocker commandLocker(&info->commandLock);
		virtio_gpu_bind_heads(info, info->layout, 0, 0, 0);
		virtio_gpu_detach_backing(info, info->displayResourceId);
		virtio_gpu_unref(info, info->displayResourceId);
		info->scanout = 0;
		info->displayResourceId = 0;
	}
	virtio_gpu_drain_queues(info);

	delete_area(info->framebufferArea);
	info->framebufferArea = -1;
	info->framebuffer = 0;
	if (info->displayCopyArea >= 0)
		delete_area(info->displayCopyArea);
	info->displayCopyArea = -1;
	info->displayCopy = 0;
	info->displayCopySize = 0;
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

	info->sharedArea = create_area("virtio_gpu shared info",
		(void**)&info->sharedInfo, B_ANY_KERNEL_ADDRESS,
		ROUND_TO_PAGE_SIZE(sharedSize), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (info->sharedArea < 0)
		return info->sharedArea;
	memset(info->sharedInfo, 0, sizeof(virtio_gpu_shared_info));

	{
		MutexLocker commandLocker(&info->commandLock);

		// so we can fit every mode with as many pixels or fewer
		info->framebufferWidth = 3840;
		info->framebufferHeight = 2160;
		info->sharedInfo->max_width = info->framebufferWidth;
		info->sharedInfo->max_height = info->framebufferHeight;

		status = virtio_gpu_get_layout(info, info->layout);
		if (status != B_OK)
			goto error;
		info->displayWidth = info->layout.width;
		info->displayHeight = info->layout.height;

		if ((info->features & VIRTIO_GPU_F_EDID) != 0)
			virtio_gpu_get_edids(info, 0);

		// The framebuffer has room for two pages of the largest mode, and
		// one row more, so that app_server can draw a frame into one while
		// the display shows the other. One page is enough to run.
		const size_t pageSize = 4 * info->framebufferWidth
			* info->framebufferHeight;
		info->framebufferSize = ROUND_TO_PAGE_SIZE(2 * pageSize
			+ 4 * VIRTIO_GPU_MAX_MODE_EDGE);
		info->framebufferArea = create_area("virtio_gpu framebuffer",
			(void**)&info->framebuffer, B_ANY_KERNEL_ADDRESS, info->framebufferSize,
			B_FULL_LOCK | B_CONTIGUOUS, B_READ_AREA | B_WRITE_AREA);
		if (info->framebufferArea < B_OK) {
			info->framebufferSize = pageSize;
			info->framebufferArea = create_area("virtio_gpu framebuffer",
				(void**)&info->framebuffer, B_ANY_KERNEL_ADDRESS,
				info->framebufferSize, B_FULL_LOCK | B_CONTIGUOUS,
				B_READ_AREA | B_WRITE_AREA);
		}
		if (info->framebufferArea < B_OK) {
			status = info->framebufferArea;
			goto error;
		}
		info->sharedInfo->frame_buffer_size = info->framebufferSize;

		info->displayCopySize = ROUND_TO_PAGE_SIZE(pageSize);
		info->displayCopyArea = create_area("virtio_gpu display copy",
			(void**)&info->displayCopy, B_ANY_KERNEL_ADDRESS,
			info->displayCopySize, B_FULL_LOCK | B_CONTIGUOUS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (info->displayCopyArea < B_OK) {
			// updates are then read from the framebuffer
			info->displayCopyArea = -1;
			info->displayCopy = 0;
			info->displayCopySize = 0;
		}

		status = virtio_gpu_create_2d(info, 1, info->displayWidth,
			info->displayHeight);
		if (status != B_OK)
			goto error;
		info->displayResourceId = 1;

		status = virtio_gpu_attach_backing(info, info->displayResourceId);
		if (status != B_OK)
			goto error;

		status = virtio_gpu_bind_heads(info, info->layout, info->displayResourceId,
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

	B_INITIALIZE_SPINLOCK(&info->updateLock);
	info->updateCondition.Init(info, "virtio_gpu updates");
	info->readCondition.Init(info, "virtio_gpu page read");
	info->drawersCondition.Init(info, "virtio_gpu page drawn");
	info->sharedInfo->page_drawers = 0;
	info->sharedInfo->draw_starts = 0;
	info->sharedInfo->copy_exclusive = 0;
	info->sharedInfo->drawers_awaited = 0;
	info->firstPending = 0;
	info->lastPending = 0;
	info->pendingFlip = false;
	info->readPage = -1;
	info->explicitOwner = NULL;
	info->pageCount = 1;
	virtio_gpu_set_shown_page_locked(info, 0);
	virtio_gpu_reset_damage_locked(info);
	info->frameInterval = 16667;
	info->pendingCount = 0;
	memset(&info->displayTimeline, 0, sizeof(info->displayTimeline));

	// Released whenever an update is on the display, or when there is none
	// to wait for. Anyone may wait for it, like for a vertical blank.
	info->retraceSem = create_sem(1, "virtio_gpu retrace");
	if (info->retraceSem < B_OK) {
		status = info->retraceSem;
		goto error;
	}
	{
		// A semaphore of the kernel's can't be waited for by applications:
		// it belongs to the team that opens the display, app_server.
		thread_info threadInfo;
		if (get_thread_info(find_thread(NULL), &threadInfo) != B_OK
			|| set_sem_owner(info->retraceSem, threadInfo.team) != B_OK) {
			delete_sem(info->retraceSem);
			info->retraceSem = -1;
		}
	}
	info->sharedInfo->retrace_sem = info->retraceSem;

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
	// On multi-output devices the compositor owns the combined mode.
	// A scanout-0 watcher must not consume its layout events.
	uint32 count = 0;
	if (info->virtio->read_device_config(info->virtio_device,
			offsetof(struct virtio_gpu_config, num_scanouts), &count,
			sizeof(count)) != B_OK || count > 1) {
		return B_NOT_SUPPORTED;
	}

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
	MutexLocker commandLocker(&info->commandLock);
	virtio_gpu_resp_display_info displayInfo = {};
	status_t status = virtio_gpu_get_display_info(info, displayInfo);
	if (status == B_OK) {
		display.width = displayInfo.pmodes[0].r.width;
		display.height = displayInfo.pmodes[0].r.height;
		display.enabled = displayInfo.pmodes[0].enabled != 0;
	}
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
	handle->team = team_get_current_team_id();
	if (info->openCount == 0)
		atomic_set(&info->displayTeam, handle->team);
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
	// explicit updates end with the handle that asked for them
	virtio_gpu_set_display_updates(info, handle, B_DISPLAY_UPDATES_AUTOMATIC);
	if (--info->openCount == 0)
		virtio_gpu_teardown_display(info);

	free(handle);
	return B_OK;
}



/*!	The display belongs to the team that sets its mode and gives it its
	updates, app_server: only that team may put a render target on it. The
	first to open the device isn't enough to go by, since others keep it
	open (accelerant clones, the host display watcher) while app_server is
	restarted, and the new app_server is then neither the first nor the
	only one.
*/
static void
virtio_gpu_set_display_team(virtio_gpu_driver_info* info,
	virtio_gpu_handle* handle)
{
	atomic_set(&info->displayTeam, handle->team);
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

		case VIRTIO_GPU_GET_LAYOUT:
		{
			if (length != sizeof(display_mode))
				return B_BAD_VALUE;
			uint32 count = 0;
			if (info->virtio->read_device_config(info->virtio_device,
					offsetof(struct virtio_gpu_config, num_scanouts),
					&count, sizeof(count)) != B_OK || count <= 1) {
				return B_NOT_SUPPORTED;
			}
			MutexLocker locker(&info->commandLock);
			if (info->explicitOwner != NULL && info->explicitOwner != handle)
				return B_NOT_ALLOWED;
			uint32 events = 0;
			status_t status = info->virtio->read_device_config(info->virtio_device,
				offsetof(struct virtio_gpu_config, events_read), &events,
				sizeof(events));
			if (status != B_OK || (events & VIRTIO_GPU_EVENT_DISPLAY) == 0)
				return B_WOULD_BLOCK;
			events = VIRTIO_GPU_EVENT_DISPLAY;
			info->virtio->write_device_config(info->virtio_device,
				offsetof(struct virtio_gpu_config, events_clear), &events,
				sizeof(events));
			virtio_gpu_layout layout;
			status = virtio_gpu_get_layout(info, layout);
			if (status != B_OK)
				return status;
			// The partition can change without changing the desktop size.
			if (layout.width == info->displayWidth
				&& layout.height == info->displayHeight) {
				if (memcmp(&layout, &info->layout, sizeof(layout)) == 0)
					return B_WOULD_BLOCK;
				uint32 resource = info->scanout != 0
					? info->scanout : info->displayResourceId;
				status = virtio_gpu_bind_heads(info, layout, resource,
					layout.width, layout.height, info->scanoutStride,
					info->scanout != 0 && info->scanoutBlob);
				if (status != B_OK)
					return status;
				info->layout = layout;
				virtio_gpu_flush_resource(info, resource, layout.width,
					layout.height);
				return B_WOULD_BLOCK;
			}
			display_mode mode = {};
			mode.virtual_width = layout.width;
			mode.virtual_height = layout.height;
			return user_memcpy(buffer, &mode, sizeof(mode));
		}

		case VIRTIO_GPU_SET_DISPLAY_MODE:
		{
			if (length != sizeof(display_mode))
				return B_BAD_VALUE;

			display_mode mode;
			if (user_memcpy(&mode, buffer, sizeof(display_mode)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker commandLocker(&info->commandLock);

			status_t status = virtio_gpu_set_display_mode(info, &mode);
			if (status == B_OK)
				virtio_gpu_set_display_team(info, handle);
			return status;
		}

		case VIRTIO_GPU_UPDATE_DISPLAY:
		{
			virtio_gpu_update_display update;
			if (length < offsetof(virtio_gpu_update_display, rects)
				|| user_memcpy(&update, buffer,
					offsetof(virtio_gpu_update_display, rects)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			if (update.count > VIRTIO_GPU_MAX_UPDATE_RECTS
				|| length < offsetof(virtio_gpu_update_display, rects)
					+ update.count * sizeof(display_update_rect)) {
				return B_BAD_VALUE;
			}
			if (user_memcpy(update.rects,
					(uint8*)buffer + offsetof(virtio_gpu_update_display, rects),
					update.count * sizeof(display_update_rect)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			if (info->explicitOwner != handle)
				return B_NOT_ALLOWED;
			return virtio_gpu_queue_updates(info, update.page, update.rects,
				update.count);
		}

		case VIRTIO_GPU_DAMAGE_GIVEN:
		{
			if (info->explicitOwner != handle)
				return B_NOT_ALLOWED;
			info->updateCondition.NotifyAll();
			return B_OK;
		}

		case VIRTIO_GPU_SET_DISPLAY_UPDATES:
		{
			uint32 mode;
			if (length < sizeof(mode)
				|| user_memcpy(&mode, buffer, sizeof(mode)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			status_t status = virtio_gpu_set_display_updates(info, handle,
				mode);
			if (status == B_OK && mode == B_DISPLAY_UPDATES_EXPLICIT)
				virtio_gpu_set_display_team(info, handle);
			return status;
		}

		case VIRTIO_GPU_DRAW_ON_PAGE:
		{
			virtio_gpu_draw_on_page draw;
			if (length < sizeof(draw)
				|| user_memcpy(&draw, buffer, sizeof(draw)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return virtio_gpu_set_page_drawing(info, handle, draw.drawing);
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
	info->displayCopyArea = -1;
	info->sharedArea = -1;
	info->requestArea = -1;
	info->stagingArea = -1;
	info->updateThread = -1;
	info->retraceSem = -1;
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

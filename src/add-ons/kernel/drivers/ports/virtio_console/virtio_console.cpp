/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Driver for the virtio console device (virtio 1.2, section 5.3), also known
 * as virtio-serial: a number of byte stream ports between the guest and the
 * host, which QEMU uses for the guest agent, the SPICE agent and consoles.
 *
 * With VIRTIO_CONSOLE_F_MULTIPORT the ports come and go through the control
 * queues: the host announces each one (DEVICE_ADD), names it (PORT_NAME) and
 * tells whether a program on its side has it open (PORT_OPEN). Every port is
 * published as /dev/ports/virtio/vport<device>p<port> and, once named, also as
 * /dev/ports/virtio/<name>, like the vportNpM and virtio-ports/<name> nodes of
 * other systems. A port can be opened once at a time; opening and closing it
 * is reported to the host.
 *
 * All queue completions are handled by one thread per device: the interrupt
 * callbacks only wake it up.
 */


#include <ctype.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <AutoDeleter.h>
#include <ByteOrder.h>
#include <condition_variable.h>
#include <device_manager.h>
#include <Drivers.h>
#include <fs/select_sync_pool.h>
#include <kernel.h>
#include <KernelExport.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <virtio.h>
#include <virtio_defs.h>
#include <vm/vm.h>


//#define TRACE_VIRTIO_CONSOLE
#ifdef TRACE_VIRTIO_CONSOLE
#	define TRACE(x...) dprintf("virtio_console: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...)	dprintf("virtio_console: " x)
#define INFO(x...)	dprintf("virtio_console: " x)


#define VIRTIO_CONSOLE_DRIVER_MODULE_NAME \
	"drivers/ports/virtio_console/driver_v1"
#define VIRTIO_CONSOLE_DEVICE_MODULE_NAME \
	"drivers/ports/virtio_console/device_v1"
#define VIRTIO_CONSOLE_DEVICE_ID_GENERATOR "virtio_console/device_id"

#define DEVICE_PATH_PREFIX "ports/virtio/"


// device features
#define VIRTIO_CONSOLE_F_SIZE			(1ULL << 0)
#define VIRTIO_CONSOLE_F_MULTIPORT		(1ULL << 1)
#define VIRTIO_CONSOLE_F_EMERG_WRITE	(1ULL << 2)

// device configuration
struct virtio_console_config {
	uint16	cols;
	uint16	rows;
	uint32	max_nr_ports;
	uint32	emerg_wr;
} _PACKED;

// control messages
struct virtio_console_control {
	uint32	id;
	uint16	event;
	uint16	value;
} _PACKED;

enum {
	VIRTIO_CONSOLE_DEVICE_READY		= 0,
	VIRTIO_CONSOLE_DEVICE_ADD		= 1,
	VIRTIO_CONSOLE_DEVICE_REMOVE	= 2,
	VIRTIO_CONSOLE_PORT_READY		= 3,
	VIRTIO_CONSOLE_CONSOLE_PORT		= 4,
	VIRTIO_CONSOLE_RESIZE			= 5,
	VIRTIO_CONSOLE_PORT_OPEN		= 6,
	VIRTIO_CONSOLE_PORT_NAME		= 7,
};


static const uint32 kBufferSize = 4096;
static const uint32 kPortBufferCount = 16;
	// per direction and port
static const uint32 kControlBufferCount = 16;
	// per direction
static const uint32 kMaxPorts = 64;
static const size_t kMaxNameLength = 128;


struct VirtioConsole;


// A DMA-able array of equally sized buffers.
struct BufferArea {
	area_id		area = -1;
	uint8*		address = NULL;
	phys_addr_t	physical = 0;
	uint32		count = 0;

	~BufferArea()
	{
		if (area >= 0)
			delete_area(area);
	}

	status_t Init(const char* name, uint32 bufferCount)
	{
		size_t size = ROUNDUP(kBufferSize * bufferCount, B_PAGE_SIZE);
		area = create_area(name, (void**)&address, B_ANY_KERNEL_ADDRESS,
			size, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (area < 0)
			return area;

		physical_entry entry;
		status_t status = get_memory_map(address, size, &entry, 1);
		if (status != B_OK)
			return status;

		physical = entry.address;
		count = bufferCount;
		memset(address, 0, size);
		return B_OK;
	}

	uint8* At(uint32 index) const
	{
		return address + index * kBufferSize;
	}

	physical_entry Entry(uint32 index, size_t length = kBufferSize) const
	{
		physical_entry entry;
		entry.address = physical + index * kBufferSize;
		entry.size = length;
		return entry;
	}
};


struct Port {
	VirtioConsole*		console;
	uint32				id;

	mutex				lock;
		// protects everything below; the console's lock comes first
	ConditionVariable	readCondition;
	ConditionVariable	writeCondition;
	select_sync_pool*	selectPool = NULL;

	virtio_queue		receiveQueue = NULL;
	virtio_queue		transmitQueue = NULL;
	bool				queuesSetUp = false;

	BufferArea			receiveBuffers;
	BufferArea			transmitBuffers;

	// received buffers, in order, not yet read
	uint32				readyBuffers[kPortBufferCount];
	uint32				readyLengths[kPortBufferCount];
	uint32				readyHead = 0;
	uint32				readyCount = 0;
	uint32				readOffset = 0;

	uint32				freeTransmitBuffers = 0;
		// bit mask

	bool				present = false;
		// announced by the host and not removed
	bool				hostConnected = false;
	bool				isConsole = false;
	bool				opened = false;

	char				name[kMaxNameLength] = {};
	char				idPath[64] = {};
	char				namePath[sizeof(DEVICE_PATH_PREFIX) + kMaxNameLength]
							= {};

	Port(VirtioConsole* console, uint32 id)
		:
		console(console),
		id(id)
	{
		mutex_init(&lock, "virtio console port");
		readCondition.Init(this, "virtio console read");
		writeCondition.Init(this, "virtio console write");
		freeTransmitBuffers = (1U << kPortBufferCount) - 1;
	}

	~Port()
	{
		if (selectPool != NULL)
			delete_select_sync_pool(selectPool);
		mutex_destroy(&lock);
	}

	bool IsReadable() const
	{
		return readyCount > 0 || !present;
	}

	bool IsWritable() const
	{
		return freeTransmitBuffers != 0 || !present;
	}

	void Notify()
	{
		// the caller holds the lock
		readCondition.NotifyAll();
		writeCondition.NotifyAll();
		if (selectPool != NULL) {
			if (IsReadable())
				notify_select_event_pool(selectPool, B_SELECT_READ);
			if (IsWritable())
				notify_select_event_pool(selectPool, B_SELECT_WRITE);
		}
	}
};


struct VirtioConsole {
	device_node*			node = NULL;
	virtio_device_interface* virtio = NULL;
	virtio_device			virtioDevice = NULL;
	uint64					features = 0;
	int32					deviceID = -1;
	uint32					maxPorts = 1;

	mutex					lock;
		// protects the port table and the control transmit queue state
	Port*					ports[kMaxPorts] = {};

	virtio_queue*			queues = NULL;
	uint32					queueCount = 0;

	virtio_queue			controlReceiveQueue = NULL;
	virtio_queue			controlTransmitQueue = NULL;
	BufferArea				controlReceiveBuffers;
	BufferArea				controlTransmitBuffers;
	uint32					freeControlBuffers = 0;
	ConditionVariable		controlCondition;
	uint8					controlMessage[kBufferSize];
		// a copy of the message being handled, for the worker thread

	sem_id					eventSem = -1;
	thread_id				thread = -1;
	bool					stopping = false;

	VirtioConsole()
	{
		mutex_init(&lock, "virtio console");
		controlCondition.Init(this, "virtio console control");
		freeControlBuffers = (1U << kControlBufferCount) - 1;
	}

	~VirtioConsole()
	{
		for (uint32 i = 0; i < kMaxPorts; i++)
			delete ports[i];
		delete[] queues;
		mutex_destroy(&lock);
	}

	bool IsMultiport() const
	{
		return (features & VIRTIO_CONSOLE_F_MULTIPORT) != 0;
	}

	uint32 ReceiveQueueIndex(uint32 port) const
	{
		return port == 0 ? 0 : 2 * port + 2;
	}
};


struct PortHandle {
	Port*	port;
	bool	nonBlocking;
};


static device_manager_info* sDeviceManager;


static const char*
get_feature_name(uint64 feature)
{
	switch (feature) {
		case VIRTIO_CONSOLE_F_SIZE:
			return "size";
		case VIRTIO_CONSOLE_F_MULTIPORT:
			return "multiport";
		case VIRTIO_CONSOLE_F_EMERG_WRITE:
			return "emergency write";
	}
	return NULL;
}


static void
queue_callback(void* driverCookie, void* cookie)
{
	VirtioConsole* console = (VirtioConsole*)driverCookie;
	release_sem_etc(console->eventSem, 1, B_DO_NOT_RESCHEDULE);
}


// #pragma mark - control messages


/*!	Takes back the control buffers the host is done with. The caller holds
	the console lock.
*/
static void
reclaim_control_buffers(VirtioConsole* console)
{
	void* cookie;
	bool freed = false;
	while (console->virtio->queue_dequeue(console->controlTransmitQueue,
			&cookie, NULL)) {
		uint32 index = (uint32)(addr_t)cookie - 1;
		console->freeControlBuffers |= 1U << index;
		freed = true;
	}
	if (freed)
		console->controlCondition.NotifyAll();
}


/*!	Sends a control message to the host. The caller holds the console lock;
	it is released while waiting for a free control buffer.
*/
static status_t
send_control(VirtioConsole* console, uint32 portID, uint16 event,
	uint16 value)
{
	if (!console->IsMultiport())
		return B_OK;

	while (console->freeControlBuffers == 0) {
		// The worker thread may be the one sending: take back what the host
		// used right here.
		reclaim_control_buffers(console);
		if (console->freeControlBuffers != 0)
			break;

		ConditionVariableEntry entry;
		console->controlCondition.Add(&entry);
		mutex_unlock(&console->lock);
		status_t status = entry.Wait(B_RELATIVE_TIMEOUT, 1000000);
		mutex_lock(&console->lock);
		if (status == B_TIMED_OUT) {
			ERROR("no control buffer for event %u of port %" B_PRIu32 "\n",
				event, portID);
			return status;
		}
	}

	uint32 index = __builtin_ctz(console->freeControlBuffers);
	console->freeControlBuffers &= ~(1U << index);

	virtio_console_control* message
		= (virtio_console_control*)console->controlTransmitBuffers.At(index);
	// the device's byte order is little endian (virtio 1.0)
	message->id = B_HOST_TO_LENDIAN_INT32(portID);
	message->event = B_HOST_TO_LENDIAN_INT16(event);
	message->value = B_HOST_TO_LENDIAN_INT16(value);

	physical_entry entry = console->controlTransmitBuffers.Entry(index,
		sizeof(virtio_console_control));
	status_t status = console->virtio->queue_request(
		console->controlTransmitQueue, &entry, NULL,
		(void*)(addr_t)(index + 1));
	if (status != B_OK) {
		console->freeControlBuffers |= 1U << index;
		ERROR("sending event %u of port %" B_PRIu32 " failed: %s\n", event,
			portID, strerror(status));
	}
	return status;
}


static void
queue_receive_buffer(Port* port, uint32 index)
{
	physical_entry entry = port->receiveBuffers.Entry(index);
	status_t status = port->console->virtio->queue_request(
		port->receiveQueue, NULL, &entry, (void*)(addr_t)(index + 1));
	if (status != B_OK) {
		ERROR("port %" B_PRIu32 ": queueing a receive buffer failed: %s\n",
			port->id, strerror(status));
	}
}


/*!	Sets up the port's queues and buffers, the first time it is announced.
	The caller holds the console lock.
*/
static status_t
init_port(VirtioConsole* console, Port* port)
{
	if (port->queuesSetUp)
		return B_OK;

	uint32 receiveIndex = console->ReceiveQueueIndex(port->id);
	if (receiveIndex + 1 >= console->queueCount)
		return B_BAD_INDEX;

	port->receiveQueue = console->queues[receiveIndex];
	port->transmitQueue = console->queues[receiveIndex + 1];

	char name[64];
	snprintf(name, sizeof(name), "virtio console %" B_PRId32 " port %"
		B_PRIu32 " rx", console->deviceID, port->id);
	status_t status = port->receiveBuffers.Init(name, kPortBufferCount);
	if (status != B_OK)
		return status;
	snprintf(name, sizeof(name), "virtio console %" B_PRId32 " port %"
		B_PRIu32 " tx", console->deviceID, port->id);
	status = port->transmitBuffers.Init(name, kPortBufferCount);
	if (status != B_OK)
		return status;

	status = console->virtio->queue_setup_interrupt(port->receiveQueue,
		queue_callback, console);
	if (status == B_OK) {
		status = console->virtio->queue_setup_interrupt(port->transmitQueue,
			queue_callback, console);
	}
	if (status != B_OK)
		return status;

	for (uint32 i = 0; i < kPortBufferCount; i++)
		queue_receive_buffer(port, i);

	port->queuesSetUp = true;
	return B_OK;
}


/*!	Publishes the port's devices. Called without the console lock: the
	device manager may call back into the driver.
*/
static void
publish_port(VirtioConsole* console, const char* path)
{
	status_t status = sDeviceManager->publish_device(console->node, path,
		VIRTIO_CONSOLE_DEVICE_MODULE_NAME);
	if (status != B_OK) {
		ERROR("publishing /dev/%s failed: %s\n", path, strerror(status));
		return;
	}
	INFO("published /dev/%s\n", path);
}


static void
unpublish_port(VirtioConsole* console, const char* path)
{
	if (path[0] == '\0')
		return;
	status_t status = sDeviceManager->unpublish_device(console->node, path);
	if (status != B_OK && status != B_ENTRY_NOT_FOUND) {
		ERROR("unpublishing /dev/%s failed: %s\n", path, strerror(status));
		return;
	}
	INFO("unpublished /dev/%s\n", path);
}


static void
add_port(VirtioConsole* console, uint32 id)
{
	char publishPath[64] = {};
	{
		MutexLocker locker(console->lock);
		if (id >= console->maxPorts || id >= kMaxPorts) {
			ERROR("host added port %" B_PRIu32 ", but there are only %"
				B_PRIu32 "\n", id, console->maxPorts);
			send_control(console, id, VIRTIO_CONSOLE_PORT_READY, 0);
			return;
		}

		Port* port = console->ports[id];
		if (port == NULL) {
			port = new(std::nothrow) Port(console, id);
			if (port == NULL) {
				send_control(console, id, VIRTIO_CONSOLE_PORT_READY, 0);
				return;
			}
			console->ports[id] = port;
		}

		if (port->present) {
			ERROR("host added port %" B_PRIu32 " twice\n", id);
			return;
		}

		status_t status = init_port(console, port);
		if (status != B_OK) {
			ERROR("setting up port %" B_PRIu32 " failed: %s\n", id,
				strerror(status));
			send_control(console, id, VIRTIO_CONSOLE_PORT_READY, 0);
			return;
		}

		{
			MutexLocker portLocker(port->lock);
			// what the port received before it was removed is stale
			while (port->readyCount > 0) {
				queue_receive_buffer(port,
					port->readyBuffers[port->readyHead]);
				port->readyHead = (port->readyHead + 1) % kPortBufferCount;
				port->readyCount--;
			}
			port->readOffset = 0;
			port->present = true;
			port->hostConnected = false;
			port->isConsole = false;
			port->name[0] = '\0';
			port->namePath[0] = '\0';
			snprintf(port->idPath, sizeof(port->idPath),
				DEVICE_PATH_PREFIX "vport%" B_PRId32 "p%" B_PRIu32,
				console->deviceID, id);
			strlcpy(publishPath, port->idPath, sizeof(publishPath));
		}

		send_control(console, id, VIRTIO_CONSOLE_PORT_READY, 1);
	}

	publish_port(console, publishPath);
}


static void
remove_port(VirtioConsole* console, uint32 id)
{
	char idPath[64] = {};
	char namePath[sizeof(DEVICE_PATH_PREFIX) + kMaxNameLength] = {};
	{
		MutexLocker locker(console->lock);
		Port* port = id < kMaxPorts ? console->ports[id] : NULL;
		if (port == NULL || !port->present)
			return;

		MutexLocker portLocker(port->lock);
		port->present = false;
		port->hostConnected = false;
		strlcpy(idPath, port->idPath, sizeof(idPath));
		strlcpy(namePath, port->namePath, sizeof(namePath));
		port->idPath[0] = '\0';
		port->namePath[0] = '\0';
		port->Notify();
			// readers see the end of the file, writers fail
	}

	// The port stays allocated: its receive buffers are still queued, and
	// the host may add it again.
	unpublish_port(console, namePath);
	unpublish_port(console, idPath);
}


static void
name_port(VirtioConsole* console, uint32 id, const char* name, size_t length)
{
	char publishPath[sizeof(DEVICE_PATH_PREFIX) + kMaxNameLength] = {};
	{
		MutexLocker locker(console->lock);
		Port* port = id < kMaxPorts ? console->ports[id] : NULL;
		if (port == NULL || !port->present || port->namePath[0] != '\0')
			return;

		MutexLocker portLocker(port->lock);
		length = min_c(length, kMaxNameLength - 1);
		size_t i = 0;
		for (; i < length && name[i] != '\0'; i++) {
			char c = name[i];
			// one path component, printable
			port->name[i] = (c == '/' || !isprint(c)) ? '_' : c;
		}
		port->name[i] = '\0';
		if (i == 0)
			return;

		snprintf(port->namePath, sizeof(port->namePath), DEVICE_PATH_PREFIX
			"%s", port->name);
		strlcpy(publishPath, port->namePath, sizeof(publishPath));
	}

	publish_port(console, publishPath);
}


static void
handle_control_message(VirtioConsole* console, const uint8* data,
	uint32 length)
{
	if (length < sizeof(virtio_console_control)) {
		ERROR("short control message (%" B_PRIu32 " bytes)\n", length);
		return;
	}

	const virtio_console_control* raw = (const virtio_console_control*)data;
	virtio_console_control message;
	message.id = B_LENDIAN_TO_HOST_INT32(raw->id);
	message.event = B_LENDIAN_TO_HOST_INT16(raw->event);
	message.value = B_LENDIAN_TO_HOST_INT16(raw->value);
	uint32 id = message.id;
	TRACE("control: port %" B_PRIu32 " event %u value %u\n", id,
		message.event, message.value);

	switch (message.event) {
		case VIRTIO_CONSOLE_DEVICE_ADD:
			add_port(console, id);
			break;

		case VIRTIO_CONSOLE_DEVICE_REMOVE:
			remove_port(console, id);
			break;

		case VIRTIO_CONSOLE_PORT_NAME:
			name_port(console, id,
				(const char*)data + sizeof(virtio_console_control),
				length - sizeof(virtio_console_control));
			break;

		case VIRTIO_CONSOLE_CONSOLE_PORT:
		case VIRTIO_CONSOLE_PORT_OPEN:
		{
			MutexLocker locker(console->lock);
			Port* port = id < kMaxPorts ? console->ports[id] : NULL;
			if (port == NULL || !port->present)
				break;

			if (message.event == VIRTIO_CONSOLE_CONSOLE_PORT) {
				// A console port is opened right away, as other systems do
				// for their console devices.
				MutexLocker portLocker(port->lock);
				port->isConsole = true;
				portLocker.Unlock();
				send_control(console, id, VIRTIO_CONSOLE_PORT_OPEN, 1);
				break;
			}

			MutexLocker portLocker(port->lock);
			port->hostConnected = message.value != 0;
			port->Notify();
			break;
		}

		case VIRTIO_CONSOLE_RESIZE:
			break;

		default:
			ERROR("unknown control event %u for port %" B_PRIu32 "\n",
				message.event, id);
			break;
	}
}


// #pragma mark - completions


static void
process_port_completions(VirtioConsole* console, Port* port)
{
	MutexLocker portLocker(port->lock);
	bool changed = false;

	void* cookie;
	uint32 length;
	while (console->virtio->queue_dequeue(port->receiveQueue, &cookie,
			&length)) {
		uint32 index = (uint32)(addr_t)cookie - 1;
		if (length == 0 || !port->present) {
			// nothing to read, or no one to read it: use it again
			queue_receive_buffer(port, index);
			continue;
		}
		uint32 slot = (port->readyHead + port->readyCount) % kPortBufferCount;
		port->readyBuffers[slot] = index;
		port->readyLengths[slot] = min_c(length, kBufferSize);
		port->readyCount++;
		changed = true;
	}

	while (console->virtio->queue_dequeue(port->transmitQueue, &cookie,
			NULL)) {
		uint32 index = (uint32)(addr_t)cookie - 1;
		port->freeTransmitBuffers |= 1U << index;
		changed = true;
	}

	if (changed)
		port->Notify();
}


static void
process_control_completions(VirtioConsole* console)
{
	void* cookie;
	uint32 length;

	{
		MutexLocker locker(console->lock);
		reclaim_control_buffers(console);
	}

	while (console->virtio->queue_dequeue(console->controlReceiveQueue,
			&cookie, &length)) {
		uint32 index = (uint32)(addr_t)cookie - 1;
		uint8* message = console->controlMessage;
			// the handlers may sleep; the buffer goes back first
		length = min_c(length, kBufferSize);
		memcpy(message, console->controlReceiveBuffers.At(index), length);

		physical_entry entry = console->controlReceiveBuffers.Entry(index);
		console->virtio->queue_request(console->controlReceiveQueue, NULL,
			&entry, (void*)(addr_t)(index + 1));

		handle_control_message(console, message, length);
	}
}


static status_t
console_thread(void* data)
{
	VirtioConsole* console = (VirtioConsole*)data;

	while (true) {
		status_t status = acquire_sem_etc(console->eventSem, 1,
			B_RELATIVE_TIMEOUT, 1000000);
		if (console->stopping)
			break;
		if (status != B_OK && status != B_TIMED_OUT)
			continue;
		// Take all pending wake-ups at once: one pass handles them.
		int32 count;
		if (get_sem_count(console->eventSem, &count) == B_OK && count > 0)
			acquire_sem_etc(console->eventSem, count, B_RELATIVE_TIMEOUT, 0);

		if (console->IsMultiport())
			process_control_completions(console);

		for (uint32 i = 0; i < kMaxPorts; i++) {
			Port* port;
			{
				MutexLocker locker(console->lock);
				port = console->ports[i];
				if (port == NULL || !port->queuesSetUp)
					continue;
			}
			// ports are never freed while the device exists
			process_port_completions(console, port);
		}
	}

	return B_OK;
}


// #pragma mark - device module API


static Port*
port_for_path(VirtioConsole* console, const char* path)
{
	const char* prefix = strstr(path, DEVICE_PATH_PREFIX);
	if (prefix == NULL)
		return NULL;

	MutexLocker locker(console->lock);
	for (uint32 i = 0; i < kMaxPorts; i++) {
		Port* port = console->ports[i];
		if (port == NULL || !port->present)
			continue;
		if (strcmp(prefix, port->idPath) == 0
			|| (port->namePath[0] != '\0'
				&& strcmp(prefix, port->namePath) == 0)) {
			return port;
		}
	}
	return NULL;
}


static status_t
virtio_console_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
virtio_console_uninit_device(void* deviceCookie)
{
}


static status_t
virtio_console_open(void* deviceCookie, const char* path, int openMode,
	void** _cookie)
{
	VirtioConsole* console = (VirtioConsole*)deviceCookie;
	Port* port = port_for_path(console, path);
	if (port == NULL)
		return ENODEV;

	PortHandle* handle = new(std::nothrow) PortHandle;
	if (handle == NULL)
		return B_NO_MEMORY;
	handle->port = port;
	handle->nonBlocking = (openMode & O_NONBLOCK) != 0;

	MutexLocker locker(console->lock);
	MutexLocker portLocker(port->lock);
	if (!port->present) {
		delete handle;
		return ENODEV;
	}
	if (port->opened) {
		delete handle;
		return B_BUSY;
	}
	port->opened = true;
	bool isConsole = port->isConsole;
	portLocker.Unlock();

	if (!isConsole)
		send_control(console, port->id, VIRTIO_CONSOLE_PORT_OPEN, 1);

	*_cookie = handle;
	return B_OK;
}


static status_t
virtio_console_close(void* cookie)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;
	VirtioConsole* console = port->console;

	MutexLocker locker(console->lock);
	MutexLocker portLocker(port->lock);
	bool tell = port->present && !port->isConsole;
	// Readers and writers waiting in this handle return now.
	port->Notify();
	portLocker.Unlock();

	if (tell)
		send_control(console, port->id, VIRTIO_CONSOLE_PORT_OPEN, 0);
	return B_OK;
}


static status_t
virtio_console_free(void* cookie)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;

	MutexLocker portLocker(port->lock);
	port->opened = false;
	// A port is open once at a time, so what is left in the pool belongs to
	// this handle. It is left there when the port went away while a select
	// was pending: the descriptor was disconnected and closed, and can't
	// deselect anymore. The Port outlives the handle and is used again when
	// the port comes back, so the entries must not stay.
	if (port->selectPool != NULL) {
		delete_select_sync_pool(port->selectPool);
		port->selectPool = NULL;
	}
	portLocker.Unlock();

	delete handle;
	return B_OK;
}


static status_t
virtio_console_read(void* cookie, off_t position, void* buffer,
	size_t* _length)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;
	size_t wanted = *_length;
	size_t done = 0;
	*_length = 0;

	if (wanted == 0)
		return B_OK;

	MutexLocker portLocker(port->lock);
	while (port->readyCount == 0) {
		if (!port->present)
			return B_OK;
			// the end of the file
		if (handle->nonBlocking)
			return B_WOULD_BLOCK;

		ConditionVariableEntry entry;
		port->readCondition.Add(&entry);
		portLocker.Unlock();
		status_t status = entry.Wait(B_CAN_INTERRUPT);
		portLocker.Lock();
		if (status != B_OK && status != B_TIMED_OUT)
			return status;
	}

	// Read what is there, without waiting for more.
	while (done < wanted && port->readyCount > 0) {
		uint32 index = port->readyBuffers[port->readyHead];
		uint32 available = port->readyLengths[port->readyHead]
			- port->readOffset;
		size_t chunk = min_c(available, wanted - done);

		status_t status;
		if (IS_USER_ADDRESS(buffer)) {
			status = user_memcpy((uint8*)buffer + done,
				port->receiveBuffers.At(index) + port->readOffset, chunk);
		} else {
			memcpy((uint8*)buffer + done,
				port->receiveBuffers.At(index) + port->readOffset, chunk);
			status = B_OK;
		}
		if (status != B_OK) {
			*_length = done;
			return done > 0 ? B_OK : B_BAD_ADDRESS;
		}

		done += chunk;
		port->readOffset += chunk;
		if (port->readOffset == port->readyLengths[port->readyHead]) {
			port->readOffset = 0;
			port->readyHead = (port->readyHead + 1) % kPortBufferCount;
			port->readyCount--;
			if (port->present)
				queue_receive_buffer(port, index);
		}
	}

	*_length = done;
	return B_OK;
}


static status_t
virtio_console_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;
	VirtioConsole* console = port->console;
	size_t wanted = *_length;
	size_t done = 0;
	*_length = 0;

	MutexLocker portLocker(port->lock);
	while (done < wanted) {
		if (!port->present)
			return done > 0 ? (*_length = done, B_OK) : (status_t)EPIPE;

		if (port->freeTransmitBuffers == 0) {
			if (handle->nonBlocking) {
				*_length = done;
				return done > 0 ? B_OK : B_WOULD_BLOCK;
			}
			ConditionVariableEntry entry;
			port->writeCondition.Add(&entry);
			portLocker.Unlock();
			status_t status = entry.Wait(B_CAN_INTERRUPT);
			portLocker.Lock();
			if (status != B_OK && status != B_TIMED_OUT) {
				*_length = done;
				return done > 0 ? B_OK : status;
			}
			continue;
		}

		uint32 index = __builtin_ctz(port->freeTransmitBuffers);
		size_t chunk = min_c(wanted - done, kBufferSize);
		status_t status;
		if (IS_USER_ADDRESS(buffer)) {
			status = user_memcpy(port->transmitBuffers.At(index),
				(const uint8*)buffer + done, chunk);
		} else {
			memcpy(port->transmitBuffers.At(index),
				(const uint8*)buffer + done, chunk);
			status = B_OK;
		}
		if (status != B_OK) {
			*_length = done;
			return done > 0 ? B_OK : B_BAD_ADDRESS;
		}

		physical_entry entry = port->transmitBuffers.Entry(index, chunk);
		status = console->virtio->queue_request(port->transmitQueue, &entry,
			NULL, (void*)(addr_t)(index + 1));
		if (status != B_OK) {
			*_length = done;
			return done > 0 ? B_OK : status;
		}
		port->freeTransmitBuffers &= ~(1U << index);
		done += chunk;
	}

	*_length = done;
	return B_OK;
}


static status_t
virtio_console_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	PortHandle* handle = (PortHandle*)cookie;

	switch (op) {
		case B_SET_NONBLOCKING_IO:
			handle->nonBlocking = true;
			return B_OK;
		case B_SET_BLOCKING_IO:
			handle->nonBlocking = false;
			return B_OK;
	}
	return B_DEV_INVALID_IOCTL;
}


static status_t
virtio_console_select(void* cookie, uint8 event, selectsync* sync)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;

	if (event != B_SELECT_READ && event != B_SELECT_WRITE)
		return B_BAD_VALUE;

	MutexLocker portLocker(port->lock);
	status_t status = add_select_sync_pool_entry(&port->selectPool, sync,
		event);
	if (status != B_OK)
		return status;

	if ((event == B_SELECT_READ && port->IsReadable())
		|| (event == B_SELECT_WRITE && port->IsWritable())) {
		notify_select_event(sync, event);
	}
	return B_OK;
}


static status_t
virtio_console_deselect(void* cookie, uint8 event, selectsync* sync)
{
	PortHandle* handle = (PortHandle*)cookie;
	Port* port = handle->port;

	MutexLocker portLocker(port->lock);
	return remove_select_sync_pool_entry(&port->selectPool, sync, event);
}


// #pragma mark - driver module API


static float
virtio_console_supports_device(device_node* parent)
{
	const char* bus;
	uint16 deviceType;

	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "virtio") != 0) {
		return 0.0;
	}

	if (sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK || deviceType != kVirtioDevConsole) {
		return 0.0;
	}

	return 0.6;
}


static status_t
virtio_console_register_device(device_node* node)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Virtio console" }},
		// the control queue has to be served all the time
		{ B_DEVICE_FLAGS, B_UINT32_TYPE, { .ui32 = B_KEEP_DRIVER_LOADED }},
		{ NULL }
	};

	return sDeviceManager->register_node(node,
		VIRTIO_CONSOLE_DRIVER_MODULE_NAME, attrs, NULL, NULL);
}


static void
virtio_console_uninit_driver(void* cookie);


static status_t
virtio_console_init_driver(device_node* node, void** _cookie)
{
	ObjectDeleter<VirtioConsole> console(new(std::nothrow) VirtioConsole);
	if (!console.IsSet())
		return B_NO_MEMORY;
	console->node = node;

	device_node* parent = sDeviceManager->get_parent_node(node);
	sDeviceManager->get_driver(parent, (driver_module_info**)&console->virtio,
		(void**)&console->virtioDevice);
	sDeviceManager->put_node(parent);

	status_t status = console->virtio->negotiate_features(
		console->virtioDevice, VIRTIO_CONSOLE_F_MULTIPORT, &console->features,
		&get_feature_name);
	if (status != B_OK)
		return status;

	if (console->IsMultiport()) {
		virtio_console_config config;
		status = console->virtio->read_device_config(console->virtioDevice,
			offsetof(virtio_console_config, max_nr_ports),
			&config.max_nr_ports, sizeof(config.max_nr_ports));
		if (status != B_OK)
			return status;
		console->maxPorts = min_c(B_LENDIAN_TO_HOST_INT32(config.max_nr_ports),
			kMaxPorts);
		if (console->maxPorts == 0)
			console->maxPorts = 1;
		console->queueCount = 2 * (console->maxPorts + 1);
	} else
		console->queueCount = 2;

	console->queues = new(std::nothrow) virtio_queue[console->queueCount];
	if (console->queues == NULL)
		return B_NO_MEMORY;
	status = console->virtio->alloc_queues(console->virtioDevice,
		console->queueCount, console->queues, NULL);
	if (status != B_OK) {
		ERROR("allocating %" B_PRIu32 " queues failed: %s\n",
			console->queueCount, strerror(status));
		return status;
	}

	status = console->virtio->setup_interrupt(console->virtioDevice, NULL,
		console.Get());
	if (status != B_OK)
		return status;

	console->deviceID = sDeviceManager->create_id(
		VIRTIO_CONSOLE_DEVICE_ID_GENERATOR);
	if (console->deviceID < 0)
		return console->deviceID;

	console->eventSem = create_sem(0, "virtio console events");
	if (console->eventSem < 0)
		return console->eventSem;

	if (console->IsMultiport()) {
		console->controlReceiveQueue = console->queues[2];
		console->controlTransmitQueue = console->queues[3];
		status = console->controlReceiveBuffers.Init(
			"virtio console control rx", kControlBufferCount);
		if (status == B_OK) {
			status = console->controlTransmitBuffers.Init(
				"virtio console control tx", kControlBufferCount);
		}
		if (status == B_OK) {
			status = console->virtio->queue_setup_interrupt(
				console->controlReceiveQueue, queue_callback, console.Get());
		}
		if (status == B_OK) {
			status = console->virtio->queue_setup_interrupt(
				console->controlTransmitQueue, queue_callback, console.Get());
		}
		if (status != B_OK)
			return status;

		for (uint32 i = 0; i < kControlBufferCount; i++) {
			physical_entry entry = console->controlReceiveBuffers.Entry(i);
			console->virtio->queue_request(console->controlReceiveQueue, NULL,
				&entry, (void*)(addr_t)(i + 1));
		}
	}

	console->thread = spawn_kernel_thread(console_thread,
		"virtio console", B_NORMAL_PRIORITY, console.Get());
	if (console->thread < 0)
		return console->thread;
	resume_thread(console->thread);

	INFO("device %" B_PRId32 ": %s, up to %" B_PRIu32 " ports\n",
		console->deviceID, console->IsMultiport() ? "multiport" : "one port",
		console->maxPorts);

	*_cookie = console.Detach();
	return B_OK;
}


static void
virtio_console_uninit_driver(void* cookie)
{
	VirtioConsole* console = (VirtioConsole*)cookie;

	console->stopping = true;
	if (console->eventSem >= 0)
		release_sem(console->eventSem);
	if (console->thread >= 0) {
		status_t result;
		wait_for_thread(console->thread, &result);
	}
	if (console->eventSem >= 0)
		delete_sem(console->eventSem);

	console->virtio->free_interrupts(console->virtioDevice);
	console->virtio->free_queues(console->virtioDevice);
	if (console->deviceID >= 0) {
		sDeviceManager->free_id(VIRTIO_CONSOLE_DEVICE_ID_GENERATOR,
			console->deviceID);
	}
	delete console;
}


static status_t
virtio_console_register_child_devices(void* cookie)
{
	VirtioConsole* console = (VirtioConsole*)cookie;

	if (!console->IsMultiport()) {
		// a single port, there from the start
		add_port(console, 0);
		return B_OK;
	}

	// The host announces its ports once we are ready.
	MutexLocker locker(console->lock);
	return send_control(console, (uint32)-1, VIRTIO_CONSOLE_DEVICE_READY, 1);
}


// #pragma mark -


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{ NULL }
};


static struct device_module_info sVirtioConsoleDevice = {
	{
		VIRTIO_CONSOLE_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	virtio_console_init_device,
	virtio_console_uninit_device,
	NULL,	// device_removed

	virtio_console_open,
	virtio_console_close,
	virtio_console_free,
	virtio_console_read,
	virtio_console_write,
	NULL,	// io
	virtio_console_control,
	virtio_console_select,
	virtio_console_deselect,
};


static struct driver_module_info sVirtioConsoleDriver = {
	{
		VIRTIO_CONSOLE_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	virtio_console_supports_device,
	virtio_console_register_device,
	virtio_console_init_driver,
	virtio_console_uninit_driver,
	virtio_console_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


module_info* modules[] = {
	(module_info*)&sVirtioConsoleDriver,
	(module_info*)&sVirtioConsoleDevice,
	NULL
};

/*
 * Copyright 2013, 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2017, Philippe Houdoin, philippe.houdoin@gmail.com.
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip6.h>
#include <sys/sockio.h>

#include <ethernet.h>
#include <kernel.h>
#include <lock.h>
#include <net_buffer.h>
#include <net_device.h>
#include <smp.h>
#include <fs/devfs.h>
#include <AutoDeleter.h>
#include <util/AutoLock.h>
#include <virtio.h>
#include <virtio_memory_map.h>

#include "ether_driver.h"
#define ETHER_ADDR_LEN	ETHER_ADDRESS_LENGTH
#include "virtio_net.h"


#define VIRTIO_NET_DRIVER_MODULE_NAME "drivers/network/virtio_net/driver_v1"
#define VIRTIO_NET_DEVICE_MODULE_NAME "drivers/network/virtio_net/device_v1"
#define VIRTIO_NET_DEVICE_ID_GENERATOR	"virtio_net/device_id"

#define ETHER_TYPE_VLAN			0x8100
#define MAX_FRAME_SIZE			(ETHER_MAX_FRAME_SIZE)
	// without VIRTIO_NET_F_MTU
#define MAX_TX_SEGMENTS			126
	// physical segments of one outgoing packet; with the header, it must
	// fit an indirect table
#define TX_INDIRECT_SIZE		(MAX_TX_SEGMENTS + 2)
#define RX_REFILL_BATCH			32
#define TX_WAIT_TIMEOUT			100000
#define RX_WAIT_TIMEOUT			10000
	// only used while receive buffers could not be allocated


//#define TRACE_VIRTIO_NET
#ifdef TRACE_VIRTIO_NET
#	define TRACE(x...) dprintf("virtio_net: " x)
#else
#	define TRACE(x...) ;
#endif
#define TRACE_ALWAYS(x...)	dprintf("virtio_net: " x)
#define ERROR(x...)			dprintf("\33[33mvirtio_net:\33[0m " x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


struct virtio_net_driver_info;


/*!	A receive buffer posted to the device: a net_buffer whose data the
	device writes directly, and which is passed up the stack as it is.
*/
struct rx_slot {
	net_buffer*			buffer;
	uint16				index;
};


struct rx_queue {
	virtio_net_driver_info* info;
	::virtio_queue		queue;
	uint16				index;

	mutex				lock;
	sem_id				done;
	rx_slot*			slots;
	uint16*				freeSlots;
	uint16				freeCount;
	uint16				slotCount;

	// a packet that spans several buffers, while they come in
	net_buffer*			partial;
	uint16				partialRemaining;
	bool				partialBad;
	virtio_net_hdr_v1	partialHeader;
};


/*!	A packet in flight to the device: its virtio header, and the net_buffer
	whose data the device reads directly. The buffer is freed when the
	device is done with it.
*/
struct tx_slot {
	virtio_net_hdr_v1*	header;
	phys_addr_t			headerPhysical;
	net_buffer*			buffer;
	uint16				index;
};


struct tx_queue {
	virtio_net_driver_info* info;
	::virtio_queue		queue;
	uint16				index;
	mutex				lock;
	sem_id				done;

	area_id				headerArea;
	tx_slot*			slots;
	uint16*				freeSlots;
	uint16				freeCount;
	uint16				slotCount;
};


struct virtio_net_ctrl_buffer {
	virtio_net_ctrl_hdr	header;
	uint8				ack;
	uint8				pad;
	uint8				data[32];
};


struct virtio_net_driver_info {
	device_node*			node;
	::virtio_device			virtio_device;
	virtio_device_interface*	virtio;

	uint64 					features;
	size_t					headerLength;
		// of the virtio_net header in front of each packet
	uint32					offload;
		// NET_DEVICE_OFFLOAD_* the stack may use

	uint32					maxPairs;
		// queue pairs the device has
	uint32					pairsCount;
		// queue pairs in use

	rx_queue*				rxQueues;
	tx_queue*				txQueues;
	uint32					rxBufferSize;

	mutex					rxLock;
	sem_id					rxDone;
	uint32					rxNext;
	int32					splitRx;
	bool					rxPosted;
	int32					closed;
	int32					removed;
		// the device is being unplugged
	int32					deviceID;
		// of net/virtio/<deviceID>

	::virtio_queue			ctrlQueue;
	mutex					ctrlLock;
	area_id					ctrlArea;
	virtio_net_ctrl_buffer*	ctrlBuffer;
	phys_addr_t				ctrlPhysical;
	bool					ctrlPending;

	bool					nonblocking;
	bool					promiscuous;
	uint32					maxframesize;
	ether_address_t			macaddr;
	sem_id					linkStateSem;

#define MAX_MULTI 128
	uint32					multiCount;
	ether_address_t			multi[MAX_MULTI];
};


typedef struct {
	virtio_net_driver_info*		info;
} virtio_net_handle;


static device_manager_info* sDeviceManager;
static net_buffer_module_info* sBufferModule;


static void virtio_net_configChanged(void* cookie);
static void virtio_net_rxDone(void* driverCookie, void* cookie);
static void virtio_net_txDone(void* driverCookie, void* cookie);
static void tx_queue_reclaim(struct tx_queue* queue);


const char*
get_feature_name(uint64 feature)
{
	switch (feature) {
		case VIRTIO_NET_F_CSUM:
			return "host checksum";
		case VIRTIO_NET_F_GUEST_CSUM:
			return "guest checksum";
		case VIRTIO_NET_F_MTU:
			return "mtu";
		case VIRTIO_NET_F_MAC:
			return "macaddress";
		case VIRTIO_NET_F_GSO:
			return "host allgso";
		case VIRTIO_NET_F_GUEST_TSO4:
			return "guest tso4";
		case VIRTIO_NET_F_GUEST_TSO6:
			return "guest tso6";
		case VIRTIO_NET_F_GUEST_ECN:
			return "guest tso6+ecn";
		case VIRTIO_NET_F_GUEST_UFO:
			return "guest ufo";
		case VIRTIO_NET_F_HOST_TSO4:
			return "host tso4";
		case VIRTIO_NET_F_HOST_TSO6:
			return "host tso6";
		case VIRTIO_NET_F_HOST_USO:
			return "host USO";
		case VIRTIO_NET_F_HOST_ECN:
			return "host tso6+ecn";
		case VIRTIO_NET_F_HOST_UFO:
			return "host UFO";
		case VIRTIO_NET_F_MRG_RXBUF:
			return "host mergerxbuffers";
		case VIRTIO_NET_F_STATUS:
			return "status";
		case VIRTIO_NET_F_CTRL_VQ:
			return "control vq";
		case VIRTIO_NET_F_CTRL_RX:
			return "rx mode";
		case VIRTIO_NET_F_CTRL_VLAN:
			return "vlan filter";
		case VIRTIO_NET_F_CTRL_RX_EXTRA:
			return "rx mode extra";
		case VIRTIO_NET_F_GUEST_ANNOUNCE:
			return "guest announce";
		case VIRTIO_NET_F_MQ:
			return "multiqueue";
		case VIRTIO_NET_F_CTRL_MAC_ADDR:
			return "set macaddress";
	}
	return NULL;
}


//	#pragma mark - packet headers


struct packet_headers {
	uint16	etherType;
	uint16	l3Offset;
	uint16	l4Offset;
	uint16	l4Length;		// TCP header length
	uint8	protocol;
	uint32	hash;
};


/*!	Parses the Ethernet, IP, and TCP/UDP headers at the start of \a buffer
	as far as the offloads and the queue selection need them.
*/
static bool
parse_headers(net_buffer* buffer, packet_headers& headers)
{
	uint8 data[ETHER_HEADER_LENGTH + 4 + sizeof(ip6_hdr) + 20];
	size_t length = min_c(sizeof(data), buffer->size);
	if (length < ETHER_HEADER_LENGTH + sizeof(struct ip))
		return false;

	void* contiguous;
	const uint8* bytes = data;
	if (sBufferModule->direct_access(buffer, 0, length, &contiguous) == B_OK)
		bytes = (const uint8*)contiguous;
	else if (sBufferModule->read(buffer, 0, data, length) != B_OK)
		return false;

	uint16 offset = 12;
	headers.etherType = (bytes[offset] << 8) | bytes[offset + 1];
	offset += 2;
	if (headers.etherType == ETHER_TYPE_VLAN) {
		headers.etherType = (bytes[offset + 2] << 8) | bytes[offset + 3];
		offset += 4;
	}
	headers.l3Offset = offset;

	uint32 hash;
	if (headers.etherType == ETHER_TYPE_IP) {
		const struct ip* ip = (const struct ip*)(bytes + offset);
		if (offset + sizeof(struct ip) > length || ip->ip_v != 4)
			return false;
		headers.protocol = ip->ip_p;
		headers.l4Offset = offset + ip->ip_hl * 4;
		hash = ip->ip_src.s_addr ^ ip->ip_dst.s_addr;
		if ((ntohs(ip->ip_off) & (IP_MF | IP_OFFMASK)) != 0) {
			// A fragment: only the first has the ports, and none can be
			// checksummed alone. Hash the addresses only, so that all
			// fragments of a datagram take the same queue.
			headers.protocol = IPPROTO_FRAGMENT;
		}
	} else if (headers.etherType == ETHER_TYPE_IPV6) {
		const struct ip6_hdr* ip6 = (const struct ip6_hdr*)(bytes + offset);
		if (offset + sizeof(struct ip6_hdr) > length)
			return false;
		// Extension headers are not followed: the stack does not use them
		// for TCP and UDP.
		headers.protocol = ip6->ip6_nxt;
		headers.l4Offset = offset + sizeof(struct ip6_hdr);
		uint32 addresses[8];
		memcpy(addresses, &ip6->ip6_src, sizeof(addresses));
			// source and destination
		hash = 0;
		for (int i = 0; i < 8; i++)
			hash ^= addresses[i];
	} else
		return false;

	headers.l4Length = 0;
	if (headers.protocol == IPPROTO_TCP || headers.protocol == IPPROTO_UDP) {
		if (headers.l4Offset + 4u <= length) {
			uint32 ports;
			memcpy(&ports, bytes + headers.l4Offset, sizeof(ports));
			hash ^= ports;
		}
		if (headers.protocol == IPPROTO_TCP
			&& headers.l4Offset + 13u <= length)
			headers.l4Length = (bytes[headers.l4Offset + 12] >> 4) * 4;
	}

	// mix the bits
	hash ^= hash >> 16;
	hash *= 0x45d9f3b;
	hash ^= hash >> 16;
	headers.hash = hash;
	return true;
}


//	#pragma mark - control queue


/*!	Executes a control command, and waits for the device to complete it. */
static status_t
virtio_net_ctrl_exec(virtio_net_driver_info* info, uint8 netClass,
	uint8 command, const void* data, size_t dataLength)
{
	if ((info->features & VIRTIO_NET_F_CTRL_VQ) == 0)
		return B_NOT_SUPPORTED;
	if (dataLength > sizeof(info->ctrlBuffer->data))
		return B_BAD_VALUE;

	MutexLocker locker(info->ctrlLock);

	// A command that timed out earlier is still owned by the device and
	// still points at the buffer. Reclaim it before reusing the buffer.
	if (info->ctrlPending) {
		if (!info->virtio->queue_dequeue(info->ctrlQueue, NULL, NULL))
			return B_BUSY;
		info->ctrlPending = false;
	}

	virtio_net_ctrl_buffer* buffer = info->ctrlBuffer;
	buffer->header.net_class = netClass;
	buffer->header.cmd = command;
	memcpy(buffer->data, data, dataLength);
	buffer->ack = VIRTIO_NET_ERR;

	const phys_addr_t physical = info->ctrlPhysical;
	physical_entry entries[3];
	entries[0].address = physical + offsetof(virtio_net_ctrl_buffer, header);
	entries[0].size = sizeof(buffer->header);
	entries[1].address = physical + offsetof(virtio_net_ctrl_buffer, data);
	entries[1].size = dataLength;
	entries[2].address = physical + offsetof(virtio_net_ctrl_buffer, ack);
	entries[2].size = sizeof(buffer->ack);

	status_t status = info->virtio->queue_request_v(info->ctrlQueue, entries,
		2, 1, NULL);
	if (status != B_OK)
		return status;

	// Give up if the host never completes the control command. The
	// request stays queued; the next call dequeues it first.
	bigtime_t deadline = system_time() + 100000;	// 100 ms
	while (!info->virtio->queue_dequeue(info->ctrlQueue, NULL, NULL)) {
		if (system_time() > deadline) {
			info->ctrlPending = true;
			return B_TIMED_OUT;
		}
		spin(10);
	}

	return buffer->ack == VIRTIO_NET_OK ? B_OK : B_IO_ERROR;
}


static status_t
virtio_net_set_rx_mode(virtio_net_driver_info* info, uint8 command, bool on)
{
	if ((info->features & VIRTIO_NET_F_CTRL_RX) == 0)
		return B_NOT_SUPPORTED;

	uint8 value = on ? 1 : 0;
	return virtio_net_ctrl_exec(info, VIRTIO_NET_CTRL_RX, command, &value,
		sizeof(value));
}


//	#pragma mark - receive


static status_t
rx_queue_post(rx_queue* queue)
{
	virtio_net_driver_info* info = queue->info;
	if (queue->freeCount == 0)
		return B_BUSY;

	net_buffer* buffer = sBufferModule->create(0);
	if (buffer == NULL)
		return B_NO_MEMORY;

	void* data;
	status_t status = sBufferModule->append_size(buffer, info->rxBufferSize,
		&data);
	if (status != B_OK || data == NULL) {
		sBufferModule->free(buffer);
		return status != B_OK ? status : B_NO_MEMORY;
	}

	// The data does not cross a page boundary more than once.
	physical_entry entries[2];
	uint32 entryCount = 2;
	status = virtio_get_wired_memory_map(VMAddressSpace::Kernel(), data,
		info->rxBufferSize, entries, &entryCount);
	if (status != B_OK) {
		sBufferModule->free(buffer);
		return status;
	}

	rx_slot* slot = &queue->slots[queue->freeSlots[--queue->freeCount]];
	slot->buffer = buffer;

	status = info->virtio->queue_request_etc(queue->queue, entries, 0,
		entryCount, slot, VIRTIO_QUEUE_REQUEST_NO_NOTIFY);
	if (status != B_OK) {
		slot->buffer = NULL;
		queue->freeSlots[queue->freeCount++] = slot->index;
		sBufferModule->free(buffer);
		return status;
	}

	return B_OK;
}


/*!	Posts receive buffers until the ring is full, or \a force is false and
	fewer than a batch would be posted. Returns whether the ring has no
	buffer at all; the device then drops packets, and no interrupt will come
	to tell that it has room again.
*/
static bool
rx_queue_refill(rx_queue* queue, bool force)
{
	if (!force && queue->freeCount < RX_REFILL_BATCH)
		return false;

	bool posted = false;
	while (queue->freeCount > 0) {
		if (rx_queue_post(queue) != B_OK)
			break;
		posted = true;
	}
	if (posted)
		queue->info->virtio->queue_notify(queue->queue);

	return queue->freeCount == queue->slotCount;
}


static void
rx_buffer_set_flags(rx_queue* queue, net_buffer* buffer,
	const virtio_net_hdr_v1& header)
{
	if ((header.flags & (VIRTIO_NET_HDR_F_DATA_VALID
			| VIRTIO_NET_HDR_F_NEEDS_CSUM)) == 0
		&& header.gso_type == VIRTIO_NET_HDR_GSO_NONE)
		return;

	packet_headers headers;
	const bool parsed = parse_headers(buffer, headers);

	// DATA_VALID: the device checked the checksums. NEEDS_CSUM: the packet
	// comes from this host and was never checksummed; the data is intact,
	// only the checksum field is incomplete. Large (GSO) packets are made
	// by the host from segments it has checked, and always need the
	// checksum.
	buffer->buffer_flags |= NET_BUFFER_L3_CHECKSUM_VALID;

	if (parsed && (headers.protocol == IPPROTO_TCP
			|| headers.protocol == IPPROTO_UDP)) {
		buffer->buffer_flags |= NET_BUFFER_L4_CHECKSUM_VALID;
	}
}


/*!	Takes the next complete packet from the queue, if there is one. With
	mergeable buffers, a packet spans the number of buffers given in its
	header; they are joined without copying.
*/
static net_buffer*
rx_queue_receive(rx_queue* queue)
{
	virtio_net_driver_info* info = queue->info;
	const bool mergeable = (info->features & VIRTIO_NET_F_MRG_RXBUF) != 0;

	while (true) {
		void* cookie;
		uint32 usedLength;
		if (!info->virtio->queue_dequeue(queue->queue, &cookie, &usedLength))
			return NULL;

		rx_slot* slot = (rx_slot*)cookie;
		net_buffer* buffer = slot->buffer;
		slot->buffer = NULL;
		queue->freeSlots[queue->freeCount++] = slot->index;

		if (usedLength > info->rxBufferSize) {
			ERROR("rx length %" B_PRIu32 " beyond the buffer\n", usedLength);
			usedLength = 0;
		}

		if (queue->partial == NULL) {
			// the first buffer of a packet
			if (usedLength <= info->headerLength) {
				if (usedLength != 0) {
					ERROR("rx length %" B_PRIu32 " too short\n", usedLength);
				}
				sBufferModule->free(buffer);
				continue;
			}

			virtio_net_hdr_v1& header = queue->partialHeader;
			memset(&header, 0, sizeof(header));
			sBufferModule->read(buffer, 0, &header, info->headerLength);
			uint16 buffers = mergeable ? header.num_buffers : 1;
			if (buffers == 0) {
				ERROR("rx packet with zero buffers\n");
				buffers = 1;
			}

			sBufferModule->trim(buffer, usedLength);
			sBufferModule->remove_header(buffer, info->headerLength);
			queue->partial = buffer;
			queue->partialRemaining = buffers - 1;
			queue->partialBad = false;
		} else {
			// a further buffer of a merged packet
			sBufferModule->trim(buffer, usedLength);
			if (queue->partialBad || usedLength == 0
				|| sBufferModule->merge(queue->partial, buffer, true)
					!= B_OK) {
				// drop the whole packet, but consume all of its buffers
				sBufferModule->free(buffer);
				queue->partialBad = true;
			}
			queue->partialRemaining--;
		}

		if (queue->partialRemaining > 0)
			continue;

		buffer = queue->partial;
		queue->partial = NULL;
		if (queue->partialBad || buffer->size < ETHER_HEADER_LENGTH) {
			ERROR("dropped a bad rx packet\n");
			sBufferModule->free(buffer);
			continue;
		}

		rx_buffer_set_flags(queue, buffer, queue->partialHeader);
		return buffer;
	}
}


static status_t
virtio_net_receive(virtio_net_driver_info* info, net_buffer** _buffer,
	rx_queue* selected = NULL)
{
	// Older stacks poll all rings in turn. In queue mode, a reader only
	// touches its own ring and sleeps on its own completion semaphore.
	const uint32 first = selected != NULL ? selected->index : 0;
	const uint32 end = selected != NULL ? first + 1 : info->pairsCount;
	const sem_id done = selected != NULL ? selected->done : info->rxDone;
	MutexLocker locker(selected != NULL ? selected->lock : info->rxLock);

	while (true) {
		// The stack takes the interface down when its reader gets
		// B_DEVICE_NOT_FOUND, and closes the device.
		if (atomic_get(&info->removed) != 0)
			return B_DEVICE_NOT_FOUND;
		if (atomic_get(&info->closed) != 0)
			return B_FILE_ERROR;
		if (selected == NULL && atomic_get(&info->splitRx) != 0)
			return B_NOT_ALLOWED;

		for (uint32 i = first; i < end; i++) {
			rx_queue* queue = selected;
			if (queue == NULL) {
				queue = &info->rxQueues[info->rxNext];
				info->rxNext = (info->rxNext + 1) % info->pairsCount;
			}

			net_buffer* buffer = rx_queue_receive(queue);
			if (buffer != NULL) {
				rx_queue_refill(queue, false);
				*_buffer = buffer;
				return B_OK;
			}
		}

		bool starved = false;
		for (uint32 i = first; i < end; i++) {
			tx_queue* txQueue = &info->txQueues[i];
			if (mutex_trylock(&txQueue->lock) == B_OK) {
				tx_queue_reclaim(txQueue);
				mutex_unlock(&txQueue->lock);
			}
			starved |= rx_queue_refill(&info->rxQueues[i], true);
		}
		if (info->nonblocking)
			return B_WOULD_BLOCK;

		bool pending = false;
		for (uint32 i = first; i < end; i++) {
			if (info->virtio->queue_enable_interrupt(info->rxQueues[i].queue))
				pending = true;
		}

		if (!pending) {
			locker.Unlock();
			status_t status = acquire_sem_etc(done, 1,
				B_CAN_INTERRUPT | (starved ? B_RELATIVE_TIMEOUT : 0),
				starved ? RX_WAIT_TIMEOUT : 0);
			if (status != B_OK && status != B_TIMED_OUT
				&& status != B_INTERRUPTED) {
				return status;
			}
			locker.Lock();
		}

		for (uint32 i = first; i < end; i++)
			info->virtio->queue_disable_interrupt(info->rxQueues[i].queue);
	}
}


static void
virtio_net_rxDone(void* driverCookie, void* cookie)
{
	rx_queue* queue = (rx_queue*)cookie;
	virtio_net_driver_info* info = queue->info;

	// The reader thread processes the queue, and enables the interrupt again
	// when it is done.
	info->virtio->queue_disable_interrupt(queue->queue);
	sem_id done = atomic_get(&info->splitRx) != 0 ? queue->done : info->rxDone;
	release_sem_etc(done, 1, B_DO_NOT_RESCHEDULE);
}


//	#pragma mark - transmit


static void
virtio_net_txDone(void* driverCookie, void* cookie)
{
	tx_queue* queue = (tx_queue*)cookie;
	queue->info->virtio->queue_disable_interrupt(queue->queue);
	release_sem_etc(queue->done, 1, B_DO_NOT_RESCHEDULE);
}


/*!	Frees the buffers the device has sent. Must be called with the queue
	locked.
*/
static void
tx_queue_reclaim(tx_queue* queue)
{
	virtio_net_driver_info* info = queue->info;
	void* cookie;
	while (info->virtio->queue_dequeue(queue->queue, &cookie, NULL)) {
		tx_slot* slot = (tx_slot*)cookie;
		sBufferModule->free(slot->buffer);
		slot->buffer = NULL;
		queue->freeSlots[queue->freeCount++] = slot->index;
	}
}


static void
tx_set_offload_header(virtio_net_driver_info* info, net_buffer* buffer,
	const packet_headers& headers, virtio_net_hdr_v1& header)
{
	if ((buffer->buffer_flags & (NET_BUFFER_L4_CHECKSUM_PARTIAL
			| NET_BUFFER_TCP_SEGMENTATION | NET_BUFFER_UDP_SEGMENTATION)) == 0)
		return;

	header.flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
	header.csum_start = headers.l4Offset;
	header.csum_offset = headers.protocol == IPPROTO_TCP
		? 16 /* offsetof(tcphdr, th_sum) */ : 6 /* offsetof(udphdr, uh_sum) */;

	if ((buffer->buffer_flags & NET_BUFFER_TCP_SEGMENTATION) != 0) {
		header.gso_type = headers.etherType == ETHER_TYPE_IP
			? VIRTIO_NET_HDR_GSO_TCPV4 : VIRTIO_NET_HDR_GSO_TCPV6;
		header.gso_size = buffer->segment_size;
		header.hdr_len = headers.l4Offset + headers.l4Length;
	} else if ((buffer->buffer_flags & NET_BUFFER_UDP_SEGMENTATION) != 0) {
		header.gso_type = VIRTIO_NET_HDR_GSO_UDP_L4;
		header.gso_size = buffer->segment_size;
		header.hdr_len = headers.l4Offset + 8;
	}
}


static status_t
virtio_net_send(virtio_net_driver_info* info, net_buffer* buffer)
{
	CALLED();

	if (buffer->size < ETHER_HEADER_LENGTH)
		return B_BAD_VALUE;
	if (atomic_get(&info->removed) != 0)
		return B_DEVICE_NOT_FOUND;

	const uint32 offloadFlags = buffer->buffer_flags
		& (NET_BUFFER_L4_CHECKSUM_PARTIAL | NET_BUFFER_TCP_SEGMENTATION
			| NET_BUFFER_UDP_SEGMENTATION);
	if (offloadFlags == 0 && buffer->size > info->maxframesize)
		return B_BAD_VALUE;

	packet_headers headers;
	bool parsed = false;
	if (offloadFlags != 0 || info->pairsCount > 1)
		parsed = parse_headers(buffer, headers);

	if (offloadFlags != 0) {
		// the stack only asks for what the device can do
		if (!parsed || (headers.protocol != IPPROTO_TCP
				&& headers.protocol != IPPROTO_UDP)
			|| ((offloadFlags & NET_BUFFER_UDP_SEGMENTATION) != 0
				&& (headers.protocol != IPPROTO_UDP || buffer->segment_size == 0
					|| (info->offload & NET_DEVICE_OFFLOAD_USO) == 0
					|| buffer->size > 65535u + headers.l3Offset))
			|| ((offloadFlags & NET_BUFFER_TCP_SEGMENTATION) != 0
				&& (headers.protocol != IPPROTO_TCP
					|| headers.l4Length < 20 || buffer->segment_size == 0
					|| buffer->size > (uint32)NET_DEVICE_TSO_MAX_SIZE
						+ headers.l3Offset))) {
			ERROR("cannot offload this packet\n");
			return B_BAD_VALUE;
		}
	}

	// A flow always uses the same queue, so that its packets stay in order.
	uint32 queueIndex = 0;
	if (info->pairsCount > 1) {
		queueIndex = parsed ? headers.hash % info->pairsCount
			: smp_get_current_cpu() % info->pairsCount;
	}
	tx_queue* queue = &info->txQueues[queueIndex];

	// Map the data for the device. A buffer in too many pieces is copied
	// into fewer, larger ones once.
	struct iovec vecs[MAX_TX_SEGMENTS];
	physical_entry entries[MAX_TX_SEGMENTS + 1];
	uint32 entryCount = 1;
	net_buffer* source = buffer;
	net_buffer* compacted = NULL;
	// a descriptor chain must not be longer than the queue
	const uint32 maxSegments = min_c((uint32)MAX_TX_SEGMENTS,
		(uint32)queue->slotCount - 1);
	while (true) {
		status_t status = B_BUFFER_OVERFLOW;
		if (sBufferModule->count_iovecs(source) <= maxSegments) {
			uint32 vecCount = sBufferModule->get_iovecs(source, vecs,
				MAX_TX_SEGMENTS);
			entryCount = 1;
			status = B_OK;
			for (uint32 i = 0; i < vecCount && status == B_OK; i++) {
				if (vecs[i].iov_len == 0)
					continue;
				uint32 count = maxSegments + 1 - entryCount;
				if (count == 0) {
					status = B_BUFFER_OVERFLOW;
					break;
				}
				// (net_buffer memory is wired kernel memory)
				status = virtio_get_wired_memory_map(VMAddressSpace::Kernel(),
					vecs[i].iov_base, vecs[i].iov_len, &entries[entryCount],
					&count);
				if (status == B_OK)
					entryCount += count;
			}
		}
		if (status == B_OK)
			break;

		if (status != B_BUFFER_OVERFLOW || compacted != NULL) {
			if (compacted != NULL)
				sBufferModule->free(compacted);
			return status;
		}
		compacted = sBufferModule->duplicate(buffer);
		if (compacted == NULL)
			return B_NO_MEMORY;
		source = compacted;
	}

	// Without indirect descriptors, the packet takes a ring descriptor per
	// segment, and the ring may run out of them before the slots do.
	const uint16 descriptorsNeeded
		= (info->features & VIRTIO_FEATURE_RING_INDIRECT_DESC) != 0
			&& entryCount > 1 ? 1 : entryCount;
	MutexLocker locker(queue->lock);

	tx_queue_reclaim(queue);
	while (queue->freeCount == 0
		|| info->virtio->queue_free_count(queue->queue) < descriptorsNeeded) {
		if (atomic_get(&info->removed) != 0) {
			if (compacted != NULL)
				sBufferModule->free(compacted);
			return B_DEVICE_NOT_FOUND;
		}
		if (info->nonblocking || atomic_get(&info->closed) != 0) {
			if (compacted != NULL)
				sBufferModule->free(compacted);
			return B_WOULD_BLOCK;
		}

		if (!info->virtio->queue_enable_interrupt(queue->queue)) {
			locker.Unlock();
			acquire_sem_etc(queue->done, 1, B_RELATIVE_TIMEOUT,
				TX_WAIT_TIMEOUT);
			locker.Lock();
		}
		info->virtio->queue_disable_interrupt(queue->queue);
		tx_queue_reclaim(queue);
	}

	tx_slot* slot = &queue->slots[queue->freeSlots[--queue->freeCount]];
	memset(slot->header, 0, sizeof(virtio_net_hdr_v1));
	if (offloadFlags != 0)
		tx_set_offload_header(info, buffer, headers, *slot->header);

	entries[0].address = slot->headerPhysical;
	entries[0].size = info->headerLength;

	status_t status = info->virtio->queue_request_etc(queue->queue, entries,
		entryCount, 0, slot, 0);
	if (status != B_OK) {
		queue->freeSlots[queue->freeCount++] = slot->index;
		locker.Unlock();
		if (compacted != NULL)
			sBufferModule->free(compacted);
		ERROR("tx queueing on queue %u failed (%s)\n", queue->index,
			strerror(status));
		return status;
	}

	// The device owns the data now; the buffer is freed when it is done.
	if (compacted != NULL) {
		slot->buffer = compacted;
		sBufferModule->free(buffer);
	} else
		slot->buffer = buffer;

	return B_OK;
}


//	#pragma mark - device setup


static status_t
init_tx_queue(virtio_net_driver_info* info, tx_queue* queue, uint16 index)
{
	queue->info = info;
	queue->index = index;
	queue->slotCount = info->virtio->queue_size(queue->queue);
	queue->slots = new(std::nothrow) tx_slot[queue->slotCount]();
	queue->freeSlots = new(std::nothrow) uint16[queue->slotCount];
	if (queue->slots == NULL || queue->freeSlots == NULL)
		return B_NO_MEMORY;

	const size_t headerSize = 16;
	uint8* headers;
	queue->headerArea = create_area("virtio net tx headers", (void**)&headers,
		B_ANY_KERNEL_ADDRESS,
		ROUNDUP(queue->slotCount * headerSize, B_PAGE_SIZE), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (queue->headerArea < 0)
		return queue->headerArea;

	for (uint16 i = 0; i < queue->slotCount; i++) {
		tx_slot& slot = queue->slots[i];
		slot.header = (virtio_net_hdr_v1*)(headers + i * headerSize);
		physical_entry entry;
		status_t status = get_memory_map(slot.header, headerSize, &entry, 1);
		if (status != B_OK)
			return status;
		slot.headerPhysical = entry.address;
		slot.index = i;
		queue->freeSlots[i] = queue->slotCount - 1 - i;
	}
	queue->freeCount = queue->slotCount;

	mutex_init(&queue->lock, "virtio net tx");
	queue->done = create_sem(0, "virtio net tx done");
	if (queue->done < 0)
		return queue->done;

	status_t status = info->virtio->queue_setup_interrupt(queue->queue,
		virtio_net_txDone, queue);
	if (status != B_OK)
		return status;

	return B_OK;
}


static status_t
init_rx_queue(virtio_net_driver_info* info, rx_queue* queue, uint16 index)
{
	queue->info = info;
	queue->index = index;
	queue->partial = NULL;
	queue->done = create_sem(0, "virtio net rx queue");
	if (queue->done < 0)
		return queue->done;
	mutex_init(&queue->lock, "virtio net rx queue");
	queue->slotCount = info->virtio->queue_size(queue->queue);
	queue->slots = new(std::nothrow) rx_slot[queue->slotCount]();
	queue->freeSlots = new(std::nothrow) uint16[queue->slotCount];
	if (queue->slots == NULL || queue->freeSlots == NULL)
		return B_NO_MEMORY;

	for (uint16 i = 0; i < queue->slotCount; i++) {
		queue->slots[i].index = i;
		queue->freeSlots[i] = queue->slotCount - 1 - i;
	}
	queue->freeCount = queue->slotCount;

	return info->virtio->queue_setup_interrupt(queue->queue, virtio_net_rxDone,
		queue);
}


/*!	Frees what the queues hold. The device must have been reset, so that it
	no longer uses the buffers.
*/
static void
free_queue_buffers(virtio_net_driver_info* info)
{
	if (info->rxQueues != NULL) {
		for (uint32 i = 0; i < info->maxPairs; i++) {
			rx_queue& queue = info->rxQueues[i];
			if (queue.done >= 0) {
				delete_sem(queue.done);
				mutex_destroy(&queue.lock);
			}
			if (queue.slots != NULL) {
				for (uint16 j = 0; j < queue.slotCount; j++) {
					if (queue.slots[j].buffer != NULL)
						sBufferModule->free(queue.slots[j].buffer);
				}
			}
			if (queue.partial != NULL)
				sBufferModule->free(queue.partial);
			delete[] queue.slots;
			delete[] queue.freeSlots;
		}
		delete[] info->rxQueues;
		info->rxQueues = NULL;
	}

	if (info->txQueues != NULL) {
		for (uint32 i = 0; i < info->maxPairs; i++) {
			tx_queue& queue = info->txQueues[i];
			if (queue.slots != NULL) {
				for (uint16 j = 0; j < queue.slotCount; j++) {
					if (queue.slots[j].buffer != NULL)
						sBufferModule->free(queue.slots[j].buffer);
				}
			}
			if (queue.headerArea >= 0)
				delete_area(queue.headerArea);
			if (queue.done >= 0) {
				delete_sem(queue.done);
				mutex_destroy(&queue.lock);
			}
			delete[] queue.slots;
			delete[] queue.freeSlots;
		}
		delete[] info->txQueues;
		info->txQueues = NULL;
	}
}


/*!	The size of the receive buffers: as large as a net_buffer holds in one
	piece. Without mergeable buffers, a whole frame must fit.
*/
static uint32
probe_rx_buffer_size()
{
	static const uint32 kSizes[] = { 1920, 1856, 1792, 1664, 1536 };
	for (size_t i = 0; i < B_COUNT_OF(kSizes); i++) {
		net_buffer* buffer = sBufferModule->create(0);
		if (buffer == NULL)
			return 0;
		void* data = NULL;
		status_t status = sBufferModule->append_size(buffer, kSizes[i], &data);
		sBufferModule->free(buffer);
		if (status == B_OK && data != NULL)
			return kSizes[i];
	}
	return 0;
}


static status_t
virtio_net_init_device(void* _info, void** _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_info;

	device_node* parent = sDeviceManager->get_parent_node(info->node);
	sDeviceManager->get_driver(parent, (driver_module_info**)&info->virtio,
		(void**)&info->virtio_device);
	sDeviceManager->put_node(parent);

	info->rxBufferSize = probe_rx_buffer_size();
	if (info->rxBufferSize == 0)
		return B_NO_MEMORY;

	uint64 deviceFeatures = 0;
	info->virtio->read_device_features(info->virtio_device, &deviceFeatures);

	uint64 supported = VIRTIO_NET_F_STATUS | VIRTIO_NET_F_MAC
		| VIRTIO_NET_F_MTU | VIRTIO_NET_F_CTRL_VQ | VIRTIO_NET_F_CTRL_RX
		| VIRTIO_NET_F_MQ | VIRTIO_NET_F_MRG_RXBUF
		| VIRTIO_NET_F_CSUM | VIRTIO_NET_F_GUEST_CSUM
		| VIRTIO_NET_F_HOST_TSO4 | VIRTIO_NET_F_HOST_TSO6 | VIRTIO_NET_F_HOST_USO
		| VIRTIO_NET_F_GUEST_TSO4 | VIRTIO_NET_F_GUEST_TSO6
		| VIRTIO_FEATURE_RING_INDIRECT_DESC | VIRTIO_FEATURE_RING_EVENT_IDX;

	// Large received packets need merged buffers; segmentation in either
	// direction needs the checksum offload of that direction.
	if ((deviceFeatures & VIRTIO_NET_F_MRG_RXBUF) == 0
		|| (deviceFeatures & VIRTIO_NET_F_GUEST_CSUM) == 0)
		supported &= ~(VIRTIO_NET_F_GUEST_TSO4 | VIRTIO_NET_F_GUEST_TSO6);
	if ((deviceFeatures & VIRTIO_NET_F_CSUM) == 0)
		supported &= ~(VIRTIO_NET_F_HOST_TSO4 | VIRTIO_NET_F_HOST_TSO6
			| VIRTIO_NET_F_HOST_USO);
	if ((deviceFeatures & VIRTIO_NET_F_CTRL_VQ) == 0)
		supported &= ~(VIRTIO_NET_F_CTRL_RX | VIRTIO_NET_F_MQ);

	// The control queue follows the last queue pair the device has.
	uint16 maxPairs = 1;
	if ((deviceFeatures & supported & VIRTIO_NET_F_MQ) != 0) {
		info->virtio->read_device_config(info->virtio_device,
			offsetof(struct virtio_net_config, max_virtqueue_pairs),
			&maxPairs, sizeof(maxPairs));
		if (maxPairs < 1
			|| 2 * (uint32)maxPairs + 1 > VIRTIO_VIRTQUEUES_MAX_COUNT) {
			ERROR("cannot use %u queue pairs\n", maxPairs);
			supported &= ~VIRTIO_NET_F_MQ;
			maxPairs = 1;
		}
	}

	status_t status = info->virtio->negotiate_features(info->virtio_device,
		supported, &info->features, &get_feature_name);
	if (status != B_OK)
		return status;

	if ((info->features & VIRTIO_NET_F_MQ) == 0)
		maxPairs = 1;
	info->maxPairs = maxPairs;
	info->pairsCount = min_c((uint32)maxPairs, (uint32)smp_get_num_cpus());

	info->headerLength = sizeof(virtio_net_hdr);
	if ((info->features & (VIRTIO_FEATURE_VERSION_1 | VIRTIO_NET_F_MRG_RXBUF))
			!= 0)
		info->headerLength = sizeof(virtio_net_hdr_v1);

	info->offload = 0;
	if ((info->features & VIRTIO_NET_F_CSUM) != 0) {
		info->offload |= NET_DEVICE_OFFLOAD_TX_CHECKSUM_IPV4
			| NET_DEVICE_OFFLOAD_TX_CHECKSUM_IPV6;
	}
	if ((info->features & VIRTIO_NET_F_HOST_TSO4) != 0)
		info->offload |= NET_DEVICE_OFFLOAD_TSO_IPV4;
	if ((info->features & VIRTIO_NET_F_HOST_TSO6) != 0)
		info->offload |= NET_DEVICE_OFFLOAD_TSO_IPV6;
	if ((info->features & VIRTIO_NET_F_HOST_USO) != 0)
		info->offload |= NET_DEVICE_OFFLOAD_USO;

	info->maxframesize = MAX_FRAME_SIZE;
	if ((info->features & VIRTIO_NET_F_MTU) != 0) {
		uint16 mtu;
		info->virtio->read_device_config(info->virtio_device,
			offsetof(struct virtio_net_config, mtu), &mtu, sizeof(mtu));
		// the MTU does not include the Ethernet header
		if (mtu >= 68)
			info->maxframesize = mtu + ETHER_HEADER_LENGTH;
	}
	if ((info->features & VIRTIO_NET_F_MRG_RXBUF) == 0) {
		// a frame must fit into one buffer
		info->maxframesize = min_c(info->maxframesize,
			info->rxBufferSize - info->headerLength);
	}

	// Indirect tables: a packet's header and data segments
	info->virtio->set_indirect_size(info->virtio_device, TX_INDIRECT_SIZE);

	uint32 queueCount = maxPairs * 2;
	if ((info->features & VIRTIO_NET_F_CTRL_VQ) != 0)
		queueCount++;
	::virtio_queue* virtioQueues = new(std::nothrow) ::virtio_queue[queueCount];
	if (virtioQueues == NULL)
		return B_NO_MEMORY;
	ArrayDeleter< ::virtio_queue> queuesDeleter(virtioQueues);

	status = info->virtio->alloc_queues(info->virtio_device, queueCount,
		virtioQueues, NULL);
	if (status != B_OK) {
		ERROR("queue allocation failed (%s)\n", strerror(status));
		return status;
	}

	// Both arrays are cleared before anything can fail, so that the error
	// path only sees initialized queues.
	info->rxQueues = new(std::nothrow) rx_queue[maxPairs];
	if (info->rxQueues == NULL) {
		status = B_NO_MEMORY;
		goto err;
	}
	for (uint32 i = 0; i < maxPairs; i++) {
		memset((void*)&info->rxQueues[i], 0, sizeof(rx_queue));
		info->rxQueues[i].done = -1;
		info->rxQueues[i].queue = virtioQueues[i * 2];
	}
	info->txQueues = new(std::nothrow) tx_queue[maxPairs];
	if (info->txQueues == NULL) {
		status = B_NO_MEMORY;
		goto err;
	}
	for (uint32 i = 0; i < maxPairs; i++) {
		memset((void*)&info->txQueues[i], 0, sizeof(tx_queue));
		info->txQueues[i].headerArea = -1;
		info->txQueues[i].done = -1;
		info->txQueues[i].queue = virtioQueues[i * 2 + 1];
	}
	if ((info->features & VIRTIO_NET_F_CTRL_VQ) != 0)
		info->ctrlQueue = virtioQueues[maxPairs * 2];

	for (uint32 i = 0; i < maxPairs; i++) {
		status = init_rx_queue(info, &info->rxQueues[i], i);
		if (status == B_OK)
			status = init_tx_queue(info, &info->txQueues[i], i);
		if (status != B_OK)
			goto err;
	}

	info->ctrlArea = create_area("virtio net control",
		(void**)&info->ctrlBuffer, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE,
		B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (info->ctrlArea < 0) {
		status = info->ctrlArea;
		goto err;
	}
	{
		physical_entry entry;
		status = get_memory_map(info->ctrlBuffer, B_PAGE_SIZE, &entry, 1);
		if (status != B_OK)
			goto err;
		info->ctrlPhysical = entry.address;
	}

	info->rxDone = create_sem(0, "virtio net rx");
	if (info->rxDone < 0) {
		status = info->rxDone;
		goto err;
	}

	mutex_init(&info->rxLock, "virtio net rx");
	mutex_init(&info->ctrlLock, "virtio net ctrl");
	info->ctrlPending = false;

	// Interrupts; this also tells the device that the driver is ready.
	status = info->virtio->setup_interrupt(info->virtio_device,
		virtio_net_configChanged, info);
	if (status != B_OK) {
		ERROR("interrupt setup failed (%s)\n", strerror(status));
		mutex_destroy(&info->rxLock);
		mutex_destroy(&info->ctrlLock);
		goto err;
	}

	// The reader thread and the senders reclaim buffers themselves; they
	// only ask for interrupts when they have to wait.
	for (uint32 i = 0; i < maxPairs; i++) {
		info->virtio->queue_disable_interrupt(info->rxQueues[i].queue);
		info->virtio->queue_disable_interrupt(info->txQueues[i].queue);
	}

	if ((info->features & VIRTIO_NET_F_CTRL_VQ) != 0)
		info->virtio->queue_disable_interrupt(info->ctrlQueue);

	if ((info->features & VIRTIO_NET_F_MQ) != 0) {
		virtio_net_ctrl_mq mq;
		mq.virtqueue_pairs = info->pairsCount;
		status = virtio_net_ctrl_exec(info, VIRTIO_NET_CTRL_MQ,
			VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET, &mq, sizeof(mq));
		if (status != B_OK) {
			// the device uses the first pair only
			ERROR("enabling %" B_PRIu32 " queue pairs failed: %s\n",
				info->pairsCount, strerror(status));
			info->pairsCount = 1;
		}
	}

	TRACE_ALWAYS("%" B_PRIu32 " of %" B_PRIu32 " queue pairs, rx buffers %"
		B_PRIu32 " bytes%s%s%s%s%s\n", info->pairsCount, info->maxPairs,
		info->rxBufferSize,
		(info->features & VIRTIO_NET_F_MRG_RXBUF) != 0 ? ", mergeable" : "",
		(info->features & VIRTIO_NET_F_GUEST_CSUM) != 0 ? ", rx checksum" : "",
		(info->features & (VIRTIO_NET_F_GUEST_TSO4 | VIRTIO_NET_F_GUEST_TSO6))
			!= 0 ? ", rx tso" : "",
		(info->offload & NET_DEVICE_OFFLOAD_TX_CHECKSUM_IPV4) != 0
			? ", tx checksum" : "",
		(info->offload & NET_DEVICE_OFFLOAD_TSO_IPV4) != 0 ? ", tx tso" : "");

	*_cookie = info;
	return B_OK;

err:
	info->virtio->free_queues(info->virtio_device);
	free_queue_buffers(info);
	if (info->ctrlArea >= 0)
		delete_area(info->ctrlArea);
	info->ctrlArea = -1;
	if (info->rxDone >= 0)
		delete_sem(info->rxDone);
	info->rxDone = -1;
	return status;
}


static void
virtio_net_uninit_device(void* _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_cookie;

	info->virtio->free_interrupts(info->virtio_device);
	// resets the device: it no longer uses any buffer
	info->virtio->free_queues(info->virtio_device);

	free_queue_buffers(info);
	info->rxPosted = false;

	mutex_destroy(&info->rxLock);
	mutex_destroy(&info->ctrlLock);
	delete_area(info->ctrlArea);
	info->ctrlArea = -1;
	delete_sem(info->rxDone);
	info->rxDone = -1;
}


static status_t
virtio_net_open(void* _info, const char* path, int openMode, void** _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_info;

	virtio_net_handle* handle = (virtio_net_handle*)malloc(
		sizeof(virtio_net_handle));
	if (handle == NULL)
		return B_NO_MEMORY;

	info->nonblocking = (openMode & O_NONBLOCK) != 0;
	handle->info = info;

	if ((info->features & VIRTIO_NET_F_MAC) != 0) {
		info->virtio->read_device_config(info->virtio_device,
			offsetof(struct virtio_net_config, mac),
			&info->macaddr, sizeof(info->macaddr));
	}

	MutexLocker locker(info->rxLock);
	atomic_set(&info->closed, 0);
	if (!info->rxPosted) {
		// The buffers stay posted until the device is uninitialized.
		for (uint32 i = 0; i < info->pairsCount; i++)
			rx_queue_refill(&info->rxQueues[i], true);
		info->rxPosted = true;
	}

	*_cookie = handle;
	return B_OK;
}


/*!	Wakes up the readers and the senders waiting for room, so that they
	see that the device was closed or removed.
*/
static void
wake_waiters(virtio_net_driver_info* info)
{
	release_sem_etc(info->rxDone, 1, B_DO_NOT_RESCHEDULE);
	for (uint32 i = 0; i < info->pairsCount; i++) {
		release_sem_etc(info->rxQueues[i].done, 1, B_DO_NOT_RESCHEDULE);
		release_sem_etc(info->txQueues[i].done, 1, B_DO_NOT_RESCHEDULE);
	}
}


static status_t
virtio_net_close(void* cookie)
{
	virtio_net_handle* handle = (virtio_net_handle*)cookie;
	CALLED();

	virtio_net_driver_info* info = handle->info;

	atomic_set(&info->closed, 1);
	wake_waiters(info);

	return B_OK;
}


static status_t
virtio_net_free(void* cookie)
{
	CALLED();
	virtio_net_handle* handle = (virtio_net_handle*)cookie;
	virtio_net_driver_info* info = handle->info;

	// free what the device has sent; the rest is freed with the device
	for (uint32 i = 0; i < info->pairsCount; i++) {
		MutexLocker locker(info->txQueues[i].lock);
		tx_queue_reclaim(&info->txQueues[i]);
	}

	free(handle);
	return B_OK;
}


static void
virtio_net_configChanged(void* cookie)
{
	virtio_net_driver_info* info = (virtio_net_driver_info*)cookie;

	if (info->linkStateSem >= 0)
		release_sem_etc(info->linkStateSem, 1, B_DO_NOT_RESCHEDULE);
}


static status_t
virtio_net_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	// CALLED();
	virtio_net_handle* handle = (virtio_net_handle*)cookie;
	virtio_net_driver_info* info = handle->info;

	// TRACE("ioctl(op = %lx)\n", op);

	switch (op) {
		case ETHER_GETADDR:
			TRACE("ioctl: get macaddr\n");
			return user_memcpy(buffer, &info->macaddr, sizeof(info->macaddr));

		case ETHER_INIT:
			TRACE("ioctl: init\n");
			return B_OK;

		case ETHER_GETFRAMESIZE:
			TRACE("ioctl: get frame size\n");
			if (length != sizeof(info->maxframesize))
				return B_BAD_VALUE;

			return user_memcpy(buffer, &info->maxframesize,
				sizeof(info->maxframesize));

		case ETHER_GET_OFFLOAD:
			if (length != sizeof(info->offload))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &info->offload, sizeof(info->offload));

		case ETHER_SETPROMISC:
		{
			TRACE("ioctl: set promisc\n");
			int32 value;
			if (length != sizeof(value))
				return B_BAD_VALUE;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			if (info->promiscuous == (value != 0))
				return B_OK;
			status_t status = virtio_net_set_rx_mode(info,
				VIRTIO_NET_CTRL_RX_PROMISC, value != 0);
			if (status == B_OK)
				info->promiscuous = value != 0;
			return status;
		}
		case ETHER_NONBLOCK:
		{
			TRACE("ioctl: non blocking ? %s\n",
				info->nonblocking ? "yes" : "no");
			int32 value;
			if (length != sizeof(value))
				return B_BAD_VALUE;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			info->nonblocking = value != 0;
			return B_OK;
		}
		case ETHER_ADDMULTI:
		{
			uint32 i, multiCount = info->multiCount;
			ether_address_t address;
			TRACE("ioctl: add multicast\n");

			if ((info->features & VIRTIO_NET_F_CTRL_RX) == 0)
				return B_NOT_SUPPORTED;

			if (multiCount == MAX_MULTI)
				return B_ERROR;

			if (user_memcpy(&address, buffer, sizeof(address)) != B_OK)
				return B_BAD_ADDRESS;

			for (i = 0; i < multiCount; i++) {
				if (memcmp(&info->multi[i], &address,
					sizeof(info->multi[0])) == 0) {
					break;
				}
			}

			if (i == multiCount) {
				info->multi[i] = address;
				info->multiCount++;
			}
			if (info->multiCount == 1) {
				TRACE("Enabling multicast\n");
				virtio_net_set_rx_mode(info, VIRTIO_NET_CTRL_RX_ALLMULTI,
					true);
			}

			return B_OK;
		}
		case ETHER_REMMULTI:
		{
			uint32 i, multiCount = info->multiCount;
			ether_address_t address;
			TRACE("ioctl: remove multicast\n");

			if ((info->features & VIRTIO_NET_F_CTRL_RX) == 0)
				return B_NOT_SUPPORTED;

			if (user_memcpy(&address, buffer, sizeof(address)) != B_OK)
				return B_BAD_ADDRESS;

			for (i = 0; i < multiCount; i++) {
				if (memcmp(&info->multi[i], &address,
					sizeof(info->multi[0])) == 0) {
					break;
				}
			}

			if (i != multiCount) {
				if (i < multiCount - 1) {
					memmove(&info->multi[i], &info->multi[i + 1],
						sizeof(info->multi[i]) * (multiCount - i - 1));
				}
				info->multiCount--;
				if (info->multiCount == 0) {
					TRACE("Disabling multicast\n");
					virtio_net_set_rx_mode(info, VIRTIO_NET_CTRL_RX_ALLMULTI,
						false);
				}
				return B_OK;
			}
			return B_BAD_VALUE;
		}
		case ETHER_SET_LINK_STATE_SEM:
		{
			sem_id sem;
			if (length != sizeof(sem))
				return B_BAD_VALUE;
			if (user_memcpy(&sem, buffer, sizeof(sem)) != B_OK)
				return B_BAD_ADDRESS;
			info->linkStateSem = sem;
			return B_OK;
		}

		case ETHER_GET_LINK_STATE:
		{
			TRACE("ioctl: get link state\n");
			ether_link_state_t state;
			uint16 status = VIRTIO_NET_S_LINK_UP;
			if ((info->features & VIRTIO_NET_F_STATUS) != 0) {
				info->virtio->read_device_config(info->virtio_device,
					offsetof(struct virtio_net_config, status),
					&status, sizeof(status));
			}
			state.media = ((status & VIRTIO_NET_S_LINK_UP) != 0 ? IFM_ACTIVE : 0)
				| IFM_ETHER | IFM_FULL_DUPLEX | IFM_10G_T;
			state.speed = 10000000000ULL;
			state.quality = 1000;

			return user_memcpy(buffer, &state, sizeof(ether_link_state_t));
		}

		case ETHER_SEND_NET_BUFFER:
			if (buffer == NULL || length == 0)
				return B_BAD_DATA;
			if (!IS_KERNEL_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return virtio_net_send(info, (net_buffer*)buffer);

		case ETHER_GET_RX_QUEUES:
		{
			if (!IS_KERNEL_ADDRESS(buffer) || length != sizeof(uint32))
				return B_BAD_VALUE;
			MutexLocker locker(info->rxLock);
			atomic_set(&info->splitRx, 1);
			*(uint32*)buffer = info->pairsCount;
			return B_OK;
		}

		case ETHER_RECEIVE_QUEUE:
		{
			if (!IS_KERNEL_ADDRESS(buffer) || length != sizeof(ether_receive_queue))
				return B_BAD_VALUE;
			ether_receive_queue* request = (ether_receive_queue*)buffer;
			if (request->index >= info->pairsCount
				|| atomic_get(&info->splitRx) == 0)
				return B_BAD_VALUE;
			return virtio_net_receive(info, &request->buffer,
				&info->rxQueues[request->index]);
		}

		case ETHER_RECEIVE_NET_BUFFER:
			if (buffer == NULL || length == 0)
				return B_BAD_DATA;
			if (!IS_KERNEL_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return virtio_net_receive(info, (net_buffer**)buffer);

		case SIOCGIFSTATS:
			break;

		default:
			ERROR("ioctl: unknown message %" B_PRIx32 "\n", op);
			break;
	}


	return B_DEV_INVALID_IOCTL;
}


//	#pragma mark - driver module API


static float
virtio_net_supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	uint16 deviceType;

	// make sure parent is really the Virtio bus manager
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false))
		return -1;

	if (strcmp(bus, "virtio"))
		return 0.0;

	// check whether it's really a Direct Access Device
	if (sDeviceManager->get_attr_uint16(parent, VIRTIO_DEVICE_TYPE_ITEM,
			&deviceType, true) != B_OK || deviceType != VIRTIO_DEVICE_ID_NETWORK)
		return 0.0;

	TRACE("Virtio network device found!\n");

	return 0.6;
}


static status_t
virtio_net_register_device(device_node* node)
{
	CALLED();

	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "Virtio Network"} },
		{ NULL }
	};

	return sDeviceManager->register_node(node, VIRTIO_NET_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
virtio_net_init_driver(device_node* node, void** cookie)
{
	CALLED();

	virtio_net_driver_info* info = (virtio_net_driver_info*)malloc(
		sizeof(virtio_net_driver_info));
	if (info == NULL)
		return B_NO_MEMORY;

	memset((void*)info, 0, sizeof(*info));

	info->node = node;
	info->linkStateSem = -1;
	info->rxDone = -1;
	info->ctrlArea = -1;
	info->deviceID = -1;

	*cookie = info;
	return B_OK;
}


static void
virtio_net_uninit_driver(void* _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_cookie;

	// A device plugged in again gets the same number.
	if (info->deviceID >= 0)
		sDeviceManager->free_id(VIRTIO_NET_DEVICE_ID_GENERATOR, info->deviceID);
	free(info);
}


/*!	The device is about to be unplugged (its PCI slot is to be ejected). The
	readers of the stack get B_DEVICE_NOT_FOUND, the stack then takes the
	interface down and closes the device, and only then can the device
	manager uninitialize the driver and let the device leave its slot.
*/
static void
virtio_net_removed(void* _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_cookie;

	atomic_set(&info->removed, 1);
	wake_waiters(info);
}


static status_t
virtio_net_register_child_devices(void* _cookie)
{
	CALLED();
	virtio_net_driver_info* info = (virtio_net_driver_info*)_cookie;
	status_t status;

	int32 id = sDeviceManager->create_id(VIRTIO_NET_DEVICE_ID_GENERATOR);
	if (id < 0)
		return id;

	char name[64];
	snprintf(name, sizeof(name), "net/virtio/%" B_PRId32,
		id);

	status = sDeviceManager->publish_device(info->node, name,
		VIRTIO_NET_DEVICE_MODULE_NAME);
	if (status != B_OK) {
		sDeviceManager->free_id(VIRTIO_NET_DEVICE_ID_GENERATOR, id);
		return status;
	}

	info->deviceID = id;
	return B_OK;
}


//	#pragma mark -


module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager},
	{NET_BUFFER_MODULE_NAME, (module_info**)&sBufferModule},
	{}
};

struct device_module_info sVirtioNetDevice = {
	{
		VIRTIO_NET_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	virtio_net_init_device,
	virtio_net_uninit_device,
	NULL, // remove,

	virtio_net_open,
	virtio_net_close,
	virtio_net_free,
	NULL,	// read
	NULL,	// write
	NULL,	// io
	virtio_net_ioctl,

	NULL,	// select
	NULL,	// deselect
};

struct driver_module_info sVirtioNetDriver = {
	{
		VIRTIO_NET_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	virtio_net_supports_device,
	virtio_net_register_device,
	virtio_net_init_driver,
	virtio_net_uninit_driver,
	virtio_net_register_child_devices,
	NULL,	// rescan
	virtio_net_removed,
};

module_info* modules[] = {
	(module_info*)&sVirtioNetDriver,
	(module_info*)&sVirtioNetDevice,
	NULL
};

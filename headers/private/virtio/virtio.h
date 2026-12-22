/*
 * Copyright 2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _VIRTIO_H_
#define _VIRTIO_H_


#include <device_manager.h>
#include <KernelExport.h>


#define VIRTIO_DEVICE_ID_NETWORK	1
#define VIRTIO_DEVICE_ID_BLOCK		2
#define VIRTIO_DEVICE_ID_CONSOLE	3
#define VIRTIO_DEVICE_ID_ENTROPY	4
#define VIRTIO_DEVICE_ID_BALLOON	5
#define VIRTIO_DEVICE_ID_IOMEMORY	6
#define VIRTIO_DEVICE_ID_RP_MESSAGE	7
#define VIRTIO_DEVICE_ID_SCSI		8
#define VIRTIO_DEVICE_ID_9P			9
#define VIRTIO_DEVICE_ID_RP_SERIAL	11
#define VIRTIO_DEVICE_ID_CAIF		12
#define VIRTIO_DEVICE_ID_GPU		16
#define VIRTIO_DEVICE_ID_INPUT		18
#define VIRTIO_DEVICE_ID_VSOCK		19
#define VIRTIO_DEVICE_ID_CRYPTO		20
#define VIRTIO_DEVICE_ID_SOUND		25

#define VIRTIO_FEATURE_TRANSPORT_MASK	((1ULL << 28) - 1)

#define VIRTIO_FEATURE_NOTIFY_ON_EMPTY		(1 << 24)
#define VIRTIO_FEATURE_ANY_LAYOUT			(1 << 27)
#define VIRTIO_FEATURE_RING_INDIRECT_DESC	(1 << 28)
#define VIRTIO_FEATURE_RING_EVENT_IDX		(1 << 29)
#define VIRTIO_FEATURE_BAD_FEATURE			(1 << 30)
#define VIRTIO_FEATURE_VERSION_1			(1ULL << 32)

// Most virtqueues a device may use. A virtio-net device with N queue pairs
// uses 2N + 1 queues.
#define VIRTIO_VIRTQUEUES_MAX_COUNT	257

// Flags for queue_request_etc()
#define VIRTIO_QUEUE_REQUEST_NO_NOTIFY	0x01
	// Do not notify the device; queue_notify() does that later, for all
	// requests queued since the last notification.

#define VIRTIO_CONFIG_STATUS_RESET	0x00
#define VIRTIO_CONFIG_STATUS_ACK	0x01
#define VIRTIO_CONFIG_STATUS_DRIVER	0x02
#define VIRTIO_CONFIG_STATUS_DRIVER_OK	0x04
#define VIRTIO_CONFIG_STATUS_FEATURES_OK	0x08
#define VIRTIO_CONFIG_STATUS_DEVICE_NEEDS_RESET	0x40
#define VIRTIO_CONFIG_STATUS_FAILED	0x80

// attributes:

// node type
#define VIRTIO_BUS_TYPE_NAME "bus/virtio/v1"
// device type (uint16)
#define VIRTIO_DEVICE_TYPE_ITEM "virtio/type"
// alignment (uint16)
#define VIRTIO_VRING_ALIGNMENT_ITEM "virtio/vring_alignment"
// version (uint8)
#define VIRTIO_VERSION_ITEM "virtio/version"

// sim cookie, issued by virtio bus manager
typedef void* virtio_sim;
// device cookie, issued by virtio bus manager
typedef void* virtio_device;
// queue cookie, issued by virtio bus manager
typedef void* virtio_queue;
// callback function for requests
typedef void (*virtio_callback_func)(void* driverCookie, void* cookie);
// callback function for interrupts
typedef void (*virtio_intr_func)(void* cookie);

#define	VIRTIO_DEVICE_MODULE_NAME "bus_managers/virtio/device/v1"

typedef struct {
	driver_module_info info;

	status_t	(*queue_interrupt_handler)(virtio_sim sim, uint16 queue);
	status_t	(*config_interrupt_handler)(virtio_sim sim);
} virtio_for_controller_interface;

#define VIRTIO_FOR_CONTROLLER_MODULE_NAME "bus_managers/virtio/controller/driver_v1"

// Bus manager interface used by Virtio controller drivers.
typedef struct {
	driver_module_info info;

	void (*set_sim)(void* cookie, virtio_sim sim);
	status_t (*read_host_features)(void* cookie, uint64* features);
	status_t (*write_guest_features)(void* cookie, uint64 features);
	uint8 (*get_status)(void* cookie);
	void (*set_status)(void* cookie, uint8 status);
	status_t (*read_device_config)(void* cookie, uint8 offset, void* buffer,
		size_t bufferSize);
	status_t (*write_device_config)(void* cookie, uint8 offset,
		const void* buffer, size_t bufferSize);

	uint16	(*get_queue_ring_size)(void* cookie, uint16 queue);
	status_t (*setup_queue)(void* cookie, uint16 queue, uint16 ringSize,
		phys_addr_t phy, phys_addr_t phyAvail, phys_addr_t phyUsed);
	status_t (*setup_interrupt)(void* cookie, uint16 queueCount);
	status_t (*free_interrupt)(void* cookie);
	void	(*notify_queue)(void* cookie, uint16 queue);

	// Looks up the device's shared memory region with the given ID (virtio
	// 1.2, 2.10). The region is device memory the driver may map; it is not
	// mapped here. Returns B_ENTRY_NOT_FOUND if the device has no such
	// region, B_NOT_SUPPORTED if the transport cannot describe one.
	status_t (*get_shared_memory_region)(void* cookie, uint8 id,
		phys_addr_t* _address, uint64* _size);
} virtio_sim_interface;


// bus manager device interface for peripheral driver
typedef struct {
	driver_module_info info;

	status_t (*negotiate_features)(virtio_device cookie, uint64 supported,
		uint64* negotiated, const char* (*get_feature_name)(uint64));

	status_t (*clear_feature)(virtio_device cookie, uint64 feature);

	status_t (*read_device_config)(virtio_device cookie, uint8 offset,
		void* buffer, size_t bufferSize);
	status_t (*write_device_config)(virtio_device cookie, uint8 offset,
		const void* buffer, size_t bufferSize);

	status_t (*alloc_queues)(virtio_device cookie, size_t count,
		virtio_queue* queues, uint16* requestedSizes);

	void (*free_queues)(virtio_device cookie);

	status_t (*setup_interrupt)(virtio_device cookie,
		virtio_intr_func config_handler, void* driverCookie);

	status_t (*free_interrupts)(virtio_device cookie);

	status_t (*queue_setup_interrupt)(virtio_queue queue,
		virtio_callback_func handler, void* cookie);

	status_t (*queue_request)(virtio_queue queue,
		const physical_entry* readEntry,
		const physical_entry* writtenEntry, void* cookie);

	status_t (*queue_request_v)(virtio_queue queue,
		const physical_entry* vector,
		size_t readVectorCount, size_t writtenVectorCount,
		void* cookie);

	bool (*queue_is_full)(virtio_queue queue);

	bool (*queue_is_empty)(virtio_queue queue);

	uint16 (*queue_size)(virtio_queue queue);

	bool (*queue_dequeue)(virtio_queue queue, void** _cookie,
		uint32* _usedLength);

	// Physical address and size of the device's shared memory region with
	// the given ID. The driver maps it itself; see virtio_sim_interface.
	status_t (*get_shared_memory_region)(virtio_device cookie, uint8 id,
		phys_addr_t* _address, uint64* _size);

	// Sets how many descriptors one indirect request may use on queues
	// allocated afterwards (only with VIRTIO_FEATURE_RING_INDIRECT_DESC).
	// The default is the ring size, at most 256.
	status_t (*set_indirect_size)(virtio_device cookie, uint16 maxEntries);

	// Like queue_request_v(), with VIRTIO_QUEUE_REQUEST_* flags.
	status_t (*queue_request_etc)(virtio_queue queue,
		const physical_entry* vector,
		size_t readVectorCount, size_t writtenVectorCount,
		void* cookie, uint32 flags);

	// Notifies the device of the requests queued with
	// VIRTIO_QUEUE_REQUEST_NO_NOTIFY, unless the device asked not to be
	// notified (VIRTIO_FEATURE_RING_EVENT_IDX or VRING_USED_F_NO_NOTIFY).
	void (*queue_notify)(virtio_queue queue);

	// Used buffer notification (interrupt) control. While a driver has
	// disabled them, the queue's interrupt handler is not called for new
	// completions (a spurious call is still possible). Enabling returns true
	// if completions are already pending: the driver must then process them
	// itself, as no interrupt may come for them.
	void (*queue_disable_interrupt)(virtio_queue queue);
	bool (*queue_enable_interrupt)(virtio_queue queue);

	// Number of free ring descriptors.
	uint16 (*queue_free_count)(virtio_queue queue);

	// The feature bits the device offers, to decide what to negotiate.
	status_t (*read_device_features)(virtio_device cookie, uint64* features);

} virtio_device_interface;


#endif	/* _VIRTIO_H_ */

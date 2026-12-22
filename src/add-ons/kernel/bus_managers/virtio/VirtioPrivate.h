/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef VIRTIO_PRIVATE_H
#define VIRTIO_PRIVATE_H


#include <new>
#include <stdio.h>
#include <string.h>

#include <lock.h>
#include <util/AutoLock.h>
#include <virtio.h>

#include "virtio_ring.h"


//#define VIRTIO_TRACE
#ifdef VIRTIO_TRACE
#	define TRACE(x...)		dprintf("\33[33mvirtio:\33[0m " x)
#else
#	define TRACE(x...)
#endif
#define TRACE_ALWAYS(x...)	dprintf("\33[33mvirtio:\33[0m " x)
#define ERROR(x...)			TRACE_ALWAYS(x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


#define VIRTIO_SIM_MODULE_NAME		"bus_managers/virtio/sim/driver_v1"


class VirtioDevice;
class VirtioQueue;

extern device_manager_info *gDeviceManager;


class VirtioDevice {
public:
								VirtioDevice(device_node *node);
								~VirtioDevice();

			status_t			InitCheck();
			uint32				ID() const { return fID; }

			status_t 			NegotiateFeatures(uint64 supported,
									uint64* negotiated,
									const char* (*get_feature_name)(uint64));
			status_t 			ClearFeature(uint64 feature);
			status_t			ReadDeviceFeatures(uint64* features);

			status_t			ReadDeviceConfig(uint8 offset, void* buffer,
									size_t bufferSize);
			status_t			WriteDeviceConfig(uint8 offset,
									const void* buffer, size_t bufferSize);
			status_t			GetSharedMemoryRegion(uint8 id,
									phys_addr_t* _address, uint64* _size);

			status_t			AllocateQueues(size_t count,
									virtio_queue *queues,
									uint16 *requestedSizes);
			void				FreeQueues();
			status_t			SetupInterrupt(virtio_intr_func config_handler,
									void *driverCookie);
			status_t			FreeInterrupts();
			status_t			SetIndirectSize(uint16 maxEntries);

			uint16				Alignment() const { return fAlignment; }
			uint64				Features() const { return fFeatures; }

			void*				DriverCookie() { return fDriverCookie; }

			status_t			SetupQueue(uint16 queueNumber, uint16 ringSize,
									phys_addr_t physAddr, phys_addr_t phyAvail,
									phys_addr_t phyUsed);
			void				NotifyQueue(uint16 queueNumber);

			status_t			QueueInterrupt(uint16 queueNumber);
			status_t			ConfigInterrupt();

private:
			void				_DumpFeatures(const char* title,
									uint64 features,
									const char* (*get_feature_name)(uint64));
			void				_DestroyQueues(size_t count);



			device_node *		fNode;
			uint32				fID;
			virtio_sim_interface *fController;
			void *				fCookie;
			status_t			fStatus;
			VirtioQueue**		fQueues;
			size_t				fQueueCount;
			uint64				fFeatures;
			uint16				fAlignment;
			uint16				fIndirectSize;
			bool				fVirtio1;

			virtio_intr_func	fConfigHandler;
			void* 				fDriverCookie;
};


class VirtioQueue {
public:
								VirtioQueue(VirtioDevice *device,
									uint16 queueNumber, uint16 ringSize,
									uint16 indirectMaxSize);
								~VirtioQueue();
			status_t			InitCheck() { return fStatus; }

			void				NotifyHost();
			status_t			Interrupt();

			bool				IsFull() const { return fRingFree == 0; }
			bool				IsEmpty() const { return fRingFree == fRingSize; }
			uint16				Size() const { return fRingSize; }
			uint16				FreeCount() const { return fRingFree; }

			VirtioDevice*		Device() { return fDevice; }

			status_t			QueueRequest(const physical_entry* vector,
									size_t readVectorCount,
									size_t writtenVectorCount,
									void *cookie, uint32 flags = 0);

			status_t			SetupInterrupt(virtio_callback_func handler,
									void *cookie);

			// for the device: enable all interrupts (after DRIVER_OK) or
			// disable them (before reset)
			void				EnableInterrupt();
			void				DisableInterrupt();

			// for drivers, see virtio_device_interface
			void				DriverDisableInterrupt();
			bool				DriverEnableInterrupt();

			bool				Dequeue(void** _cookie = NULL,
									uint32* _usedLength = NULL);

private:
			void				_SetInterruptsEnabled(bool enabled);
			bool				_NeedsNotification();
			uint16				_QueueVector(uint16 insertIndex,
									struct vring_desc *desc,
									const physical_entry* vector,
									size_t readVectorCount,
									size_t writtenVectorCount);
			status_t			_AllocateIndirectTables();

			VirtioDevice*		fDevice;
			uint16				fQueueNumber;
			uint16				fRingSize;
			uint16				fRingFree;

			struct vring		fRing;
			uint16				fRingHeadIndex;
			uint16				fRingUsedIndex;
				// next used ring entry to dequeue
			uint16				fAvailableIndex;
				// shadow of fRing.avail->idx
			uint16				fNotifiedIndex;
				// avail index the device was last told about
			bool				fEventIndex;
			bool				fDriverDisabledInterrupts;
			bool				fInterruptsEnabled;
			status_t			fStatus;
			size_t 				fAreaSize;
			area_id				fArea;

			// indirect descriptor tables, one per ring descriptor
			uint16				fIndirectMaxSize;
			size_t				fIndirectTableSize;
			area_id				fIndirectArea;
			uint8*				fIndirectTables;
			phys_addr_t*		fIndirectPhysical;

			// per head descriptor: the request's cookie and how many ring
			// descriptors it uses
			void**				fCookies;
			uint16*				fChainLength;

			virtio_callback_func fCallback;
			void*				fCookie;

			spinlock			fLock;
};

#endif // VIRTIO_PRIVATE_H

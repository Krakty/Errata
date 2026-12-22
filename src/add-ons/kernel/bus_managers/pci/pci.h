/*
 * Copyright 2003-2008, Marcus Overhagen. All rights reserved.
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef __PCI_H__
#define __PCI_H__

#include <bus/PCI.h>

#include <VectorMap.h>
#include <lock.h>

#include "pci_msi.h"


#define TRACE_PCI
#ifndef TRACE_PCI
#	define TRACE(x)
#else
#	define TRACE(x) dprintf x
#endif

struct PCIDev;
struct hotplug_slot;


class PCIResourceWindow {
public:
	status_t		AllocateResource(uint64 size, uint64 alignment, pci_resource_range& out, uint8 flags);
	void			FreeResource(pci_resource_range resource);
	status_t		ReserveResource(uint64 start, uint64 size, pci_resource_range& out);

private:
	void			_MergeResourcesAt(int lower, int upper);

	Vector<pci_resource_range> fResources;
};


struct PCIBus {
	PCIDev *			parent;
	PCIDev *			child;
	uint8				domain;
	uint8				bus;

	PCIResourceWindow	io_window;
	PCIResourceWindow	memory_window;

	PCIBus *			next_root;
		// the next root bus of the domain; root busses only
};


struct PCIDev {
	PCIDev *			next;
	PCIBus *			parent;
	PCIBus *			child;
	uint8				domain;
	uint8				bus;
	uint8				device;
	uint8				function;
	pci_info			info;

	msi_info			msi;
	msix_info			msix;
	ht_mapping_info		ht_mapping;

	pci_resource_range	bar[6];

	// hot plug state, protected by the hot plug lock (pci_hotplug.cpp)
	bool				driver_initialized;
		// the device node of this function has its driver initialized
	bool				removing;
		// its device node was unregistered; waiting for the driver to go
	void*				eject_handle;
		// ACPI slot object to eject once all functions of the slot are gone
	hotplug_slot*		native_slot;
		// native hot plug slot (PCIe port or SHPC) to turn off once it is
		// empty

	// The address space a bridge forwards to its secondary bus (I/O,
	// memory, prefetchable memory), taken from the windows of its own bus.
	// Hot plug gives it back when the bridge goes away.
	pci_resource_range	bridge_window[3];
};


/*!	What a hot added bridge gets beyond what is behind it when it is added,
	if devices can be hot plugged behind it; the firmware can say more
	through the resource reserve capability of the bridge.
	Set from the driver settings (pci_hotplug.cpp).
*/
struct hotplug_reserve {
	uint32	busses;			// spare bus numbers behind it
	uint32	busses_max;		// at most, also when the bridge asks for more
	uint64	memory;
	uint64	io;
};


// a range of bus numbers, as from the _CRS of a host bridge
struct pci_bus_range {
	uint8	first;
	uint8	last;
};


/*!	QEMU's resource reserve capability (a vendor specific capability of
	Red Hat bridges); fields that are not set are 0.
*/
struct bridge_resource_reserve {
	uint32	busses;
	uint64	io;
	uint64	memory;
	uint64	prefetchable;
	bool	prefetchable_32bit;
		// the prefetchable memory must be below 4 GB
};


struct bridge_bus_windows;

struct domain_data {
	~domain_data()
	{
#if !(defined(__i386__) || defined(__x86_64__))
		if (io_port_area >= 0)
			delete_area(io_port_area);
#endif
	}

	// These two are set in PCI::AddController:
	pci_controller_module_info *controller;
	void *				controller_cookie;
	device_node *		root_node;
	PCIBus *			bus;
		// the root bus of the controller, followed by those of other host
		// bridges in the domain (next_root)

	// All the rest is set in PCI::InitDomainData
	int					max_bus_devices;
	uint8				start_bus;
	uint8				end_bus;
	Vector<pci_resource_range> ranges;

#if !(defined(__i386__) || defined(__x86_64__))
	area_id				io_port_area = -1;
	uint8 *				io_port_adr = NULL;
#endif
};


class PCI {
public:
							PCI();
							~PCI();

			void			InitDomainData(domain_data &data);
			void			InitBus(PCIBus *bus);

			status_t		AddController(pci_controller_module_info *controller,
								void *controllerCookie, device_node *rootNode,
								domain_data **domainData);

			status_t		LookupRange(uint32 type, phys_addr_t pciAddr,
								uint8 &domain, pci_resource_range &range, uint8 **mappedAdr = NULL);

			status_t		GetNthInfo(long index, pci_info *outInfo);

			status_t		ReadConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size,
								uint32 *value);
			uint32			ReadConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size);
			uint32			ReadConfig(PCIDev *device, uint16 offset,
								uint8 size);

			status_t		WriteConfig(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint16 offset, uint8 size,
								uint32 value);
			status_t		WriteConfig(PCIDev *device, uint16 offset,
								uint8 size, uint32 value);

			status_t		FindCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint8 capID,
								uint8 *offset = NULL);
			status_t		FindCapability(PCIDev *device, uint8 capID,
								uint8 *offset = NULL);
			status_t		FindExtendedCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint16 capID,
								uint16 *offset = NULL);
			status_t		FindExtendedCapability(PCIDev *device,
								uint16 capID, uint16 *offset = NULL);
			status_t		FindHTCapability(uint8 domain, uint8 bus,
								uint8 device, uint8 function, uint16 capID,
								uint8 *offset);
			status_t		FindHTCapability(PCIDev *device,
								uint16 capID, uint8 *offset = NULL);

			status_t		ResolveVirtualBus(uint8 virtualBus, uint8 *domain,
								uint8 *bus);

			PCIDev *		FindDevice(uint8 domain, uint8 bus, uint8 device,
								uint8 function);

			void			ClearDeviceStatus(PCIBus *bus, bool dumpStatus);

			uint8			GetPowerstate(PCIDev *device);
			status_t		GetPowerstate(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint8* state);
			void			SetPowerstate(PCIDev *device, uint8 state);
			status_t		SetPowerstate(uint8 domain, uint8 bus, uint8 device,
								uint8 function, uint8 newState);

			void			RefreshDeviceInfo();

			status_t		UpdateInterruptLine(uint8 domain, uint8 bus,
								uint8 device, uint8 function,
								uint8 newInterruptLineValue);

			uint32			GetMSICount(PCIDev *device);
			status_t		ConfigureMSI(PCIDev *device, uint32 count, uint32 *startVector);
			status_t		UnconfigureMSI(PCIDev *device);
			status_t		EnableMSI(PCIDev *device);
			status_t		DisableMSI(PCIDev *device);
			uint32			GetMSIXCount(PCIDev *device);
			status_t		ConfigureMSIX(PCIDev *device, uint32 count, uint32 *startVector);
			status_t		EnableMSIX(PCIDev *device);

			// hot plug (pci_hotplug.cpp)
			const hotplug_reserve &	HotplugReserve() const
								{ return fHotplugReserve; }
			void			SetHotplugReserve(const hotplug_reserve &reserve)
								{ fHotplugReserve = reserve; }
			PCIDev *		HotplugCreateDevice(PCIBus *bus, uint8 device,
								uint8 function);
			status_t		HotplugConfigureBridge(PCIDev *bridge,
								uint8 secondaryBus, uint8 lastBus,
								uint8 *_subordinateBus);
			status_t		HotplugRenumberBus(PCIBus *bus,
								const pci_bus_range *excluded,
								int32 excludedCount, uint8 limit,
								uint8 *_first, uint8 *_last);
			void			HotplugDeleteDevice(PCIDev *device);
			void			HotplugLinkDevice(PCIDev *device);
			void			HotplugUnlinkDevice(PCIDev *device);
			PCIBus *		FindBus(uint8 domain, uint8 bus);
			uint8			DomainCount() const { return fDomainCount; }

	static	PCIBus *		RootBusOf(PCIBus *bus);

private:
			void			_EnumerateBus(uint8 domain, uint8 bus,
								uint8 *subordinateBus = NULL, uint8 depth = 0,
								uint8 maxBus = 0xff);
			bool			_ScanBridgeTopology(uint8 domain, uint8 bus,
								bool assignInvalid, bridge_bus_windows *windows);

			void			_FixupDevices(uint8 domain, uint8 bus);

			void			_AddHostBridgeWindows(uint8 domain);
			void			_AddHostBridgeRootBusses(uint8 domain);

			void			_DiscoverBus(PCIBus *bus);
			void			_DiscoverDevice(PCIBus *bus, uint8 dev,
								uint8 function);

			PCIDev *		_CreateDevice(PCIBus *parent, uint8 dev,
								uint8 function);
			PCIBus *		_CreateBus(PCIDev *parent, uint8 domain,
								uint8 bus);

			status_t		_GetNthInfo(PCIBus *bus, long *currentIndex,
								long wantIndex, pci_info *outInfo);
			void			_ReadBasicInfo(PCIDev *dev);
			void			_ReadHeaderInfo(PCIDev *dev);

			void			_ConfigureBridges(PCIBus *bus);
			void			_ReserveBARs(PCIBus *bus);
			void			_ReserveDeviceBARs(PCIBus *bus, PCIDev *dev);
			void			_AssignBARs(PCIBus *bus);
			void			_AssignDeviceBARs(PCIBus *bus, PCIDev *dev);
			void			_ReserveBridgeWindows(PCIDev *dev);
			status_t		_AllocateBridgeWindows(PCIDev *bridge);
			void			_FreeBridgeWindows(PCIDev *bridge);
			void			_DisableBridgeWindows(PCIDev *bridge);
			bool			_IsHotplugBridge(PCIDev *bridge);
			bool			_ReadResourceReserve(PCIDev *bridge,
								bridge_resource_reserve &reserve);
			uint8			_BusReserve(PCIDev *bridge);
			void			_BridgeWindowsNeeded(PCIDev *bridge,
								uint64 &memory, uint64 &prefetchable,
								uint64 &io, uint64 *_minimumMemory = NULL,
								uint64 *_minimumIO = NULL);

			PCIDev *		_HotplugProbeDevice(PCIBus *bus, uint8 device,
								uint8 function);
			void			_HotplugEnableDevice(PCIDev *dev);
			status_t		_HotplugScanBridge(PCIDev *bridge,
								uint8 secondaryBus, uint8 lastBus,
								uint8 *_subordinateBus);
			status_t		_HotplugSetUpBridge(PCIDev *bridge);
			void			_RefreshDeviceInfo(PCIBus *bus);

			uint64			_BarSize(uint64 bits);
			size_t			_GetBarInfo(PCIDev *dev, uint8 offset,
								uint32 &ramAddress, uint32 &pciAddress,
								uint32 &size, uint8 &flags,
								uint32 *highRAMAddress = NULL,
								uint32 *highPCIAddress = NULL,
								uint32 *highSize = NULL);
			void			_GetRomBarInfo(PCIDev *dev, uint8 offset,
								uint32 &address, uint32 *size = NULL,
								uint8 *flags = NULL);

public:
			domain_data *	_GetDomainData(uint8 domain);

private:
			status_t		_CreateVirtualBus(uint8 domain, uint8 bus,
								uint8 *virtualBus);

			int				_NumFunctions(uint8 domain, uint8 bus,
								uint8 device);
			PCIDev *		_FindDevice(PCIBus *current, uint8 domain,
								uint8 bus, uint8 device, uint8 function);
			PCIBus *		_FindBus(PCIBus *current, uint8 bus);
			uint8			_HighestBusNumber(PCIBus *current);

			void			_HtMSIMap(PCIDev *device, uint64 address);
			void			_ReadMSIInfo(PCIDev *device);
			void			_ReadMSIXInfo(PCIDev *device);
			void			_ReadHtMappingInfo(PCIDev *device);
			status_t		_UnconfigureMSIX(PCIDev *device);
			phys_addr_t		_BarAddress(PCIDev *device, uint8 bar);
			status_t		_DisableMSIX(PCIDev *device);

			void			_EnableBusMasterOnBridges(PCIDev *device);

private:
	enum { MAX_PCI_DOMAINS = 8 };

	domain_data				fDomainData[MAX_PCI_DOMAINS];
	uint8					fDomainCount;
	bool					fBusEnumeration;

	typedef VectorMap<uint8, uint16> VirtualBusMap;

	VirtualBusMap			fVirtualBusMap;
	int						fNextVirtualBus;

	rw_lock					fTreeLock;
	hotplug_reserve			fHotplugReserve;
		// protects the bus and device lists against hot plug; they do not
		// change otherwise once a domain has been added. Only the hot plug
		// thread changes them, so it can walk them without the lock.
};

extern PCI *gPCI;



extern "C" {

status_t	pci_init(void);
status_t	pci_init_deferred(void);
void		pci_uninit(void);

long		pci_get_nth_pci_info(long index, pci_info *outInfo);

uint32		pci_read_config(uint8 virtualBus, uint8 device, uint8 function,
				uint16 offset, uint8 size);
void		pci_write_config(uint8 virtualBus, uint8 device, uint8 function,
				uint16 offset, uint8 size, uint32 value);

void		__pci_resolve_virtual_bus(uint8 virtualBus, uint8 *domain, uint8 *bus);

}

#endif	/* __PCI_H__ */

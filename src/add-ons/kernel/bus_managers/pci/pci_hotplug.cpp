/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	PCI hot plug.

	Two kinds of hot plug controllers are handled: the firmware, through
	ACPI, which this file deals with, and native PCIe hot plug ports, which
	pcie_hotplug.cpp deals with. The _OSC method of the host bridge decides
	which one the OS uses: when the firmware grants the OS native PCIe hot
	plug control, the ports are used directly; otherwise ACPI stays in
	charge.

	Firmware that does the hot plug of a PCI slot itself (QEMU by default,
	and many machines whose _OSC keeps hot plug control) announces it with
	a Notify() on the ACPI object of the slot:
	- Bus Check (0) or Device Check (1): a device may have been added to
	  the slot, or removed from it;
	- Eject Request (3): the device should be removed; the OS stops using
	  it and then runs the _EJ0 method of the slot, which powers it off
	  (QEMU removes it from the machine at that point).

	Notifications arrive on the ACPI notify thread. They are queued, and a
	thread of our own handles them: adding a device registers its node,
	whose drivers are then loaded, and removing one waits for its drivers
	to let go, which can take as long as a file descriptor stays open.

	A device whose node was unregistered remains in the PCI tree until its
	driver is uninitialized: pci_hotplug_driver_uninitialized() then has
	the thread take it out of the tree, give its address space back to the
	bridge, and complete the eject. A device that is kept open therefore
	stays in the slot until it is closed.

	A hot added PCI-to-PCI bridge gets bus numbers and windows, and the
	devices behind it are added with it. Its hot plug controller, a
	Standard Hot-Plug Controller (shpc_hotplug.cpp) or the slots of the
	Downstream Ports of a switch (pcie_hotplug.cpp), is set up then: devices
	plugged in behind it later are added and removed through it. A bridge
	is removed depth first: the devices behind it go before it does, and
	its hot plug controller is let go of before it is deleted.
*/


#include <new>
#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <acpi.h>
#include <KernelExport.h>
#include <driver_settings.h>
#include <condition_variable.h>
#include <lock.h>
#include <util/AutoLock.h>

#include "pci.h"
#include "pci_acpi.h"
#include "pci_hotplug.h"
#include "pci_private.h"


//#define TRACE_PCI_HOTPLUG
#ifdef TRACE_PCI_HOTPLUG
#	define HP_TRACE(x...) dprintf("PCI: hotplug: " x)
#else
#	define HP_TRACE(x...)
#endif
#define HP_INFO(x...) dprintf("PCI: hotplug: " x)


// ACPICA's ACPI_ROOT_OBJECT: a notify handler installed on it gets the
// notifications of every object.
#define ACPI_ROOT_OBJECT			((acpi_handle)~(addr_t)0)

#define ACPI_NOTIFY_BUS_CHECK		0
#define ACPI_NOTIFY_DEVICE_CHECK	1
#define ACPI_NOTIFY_EJECT_REQUEST	3

#define MAX_BRIDGE_DEPTH			8
#define FUNCTIONS_PER_DEVICE		8
#define DEVICES_PER_BUS				32


struct hotplug_event {
	hotplug_event*	next;
	acpi_handle		handle;
	uint32			value;
};


static acpi_module_info* sACPI;

// protects everything below, and the hot plug state of each PCIDev
static mutex sLock = MUTEX_INITIALIZER("pci hotplug");
static ConditionVariable sCondition;
	// also notified from the interrupt handlers of native hot plug ports
static int32 sWakeUps;
	// set when the condition was notified without the lock
static hotplug_event* sFirstEvent;
static hotplug_event* sLastEvent;
static bool sCheckRemovals;
static bool sInitialized;

// devices whose node was unregistered; only the hot plug thread uses it
static PCIDev* sRemovals[DEVICES_PER_BUS * FUNCTIONS_PER_DEVICE];
static uint32 sRemovalCount;

#define OSC_CONTROL_NATIVE_HOTPLUG	(1 << 0)
#define OSC_CONTROL_SHPC_HOTPLUG	(1 << 1)
#define OSC_CONTROL_PCIE_CAPABILITY	(1 << 4)
#define OSC_SUPPORT_EXT_CONFIG		(1 << 0)
#define OSC_SUPPORT_MSI				(1 << 4)
#define OSC_RESULT_ERRORS			0x0e
	// _OSC failure, unrecognized UUID, unrecognized revision

// The ACPI host bridges, set before the thread starts: their bus numbers,
// whether their root bus is in the PCI tree, and what their _OSC granted
// the OS. Renumbering stays within the bus numbers of the host bridge of
// the bus, and out of those of the others.
struct hotplug_host_bridge {
	char			path[64];
	uint64			segment;
	uint8			base_bus;
	pci_bus_range	busses;
	bool			known;
	uint8			domain;
	uint32			osc_control;
};
static hotplug_host_bridge sHostBridges[PCI_ACPI_MAX_HOST_BRIDGES];
static int32 sHostBridgeCount;


static const char*
notify_name(uint32 value)
{
	switch (value) {
		case ACPI_NOTIFY_BUS_CHECK:
			return "bus check";
		case ACPI_NOTIFY_DEVICE_CHECK:
			return "device check";
		case ACPI_NOTIFY_EJECT_REQUEST:
			return "eject request";
	}
	return "notify";
}


//	#pragma mark - ACPI namespace


static status_t
evaluate_integer(acpi_handle handle, const char* name, uint64* _value)
{
	acpi_object_type object;
	if (sACPI->evaluate_object(handle, name, NULL, &object, sizeof(object))
			!= B_OK) {
		return B_ENTRY_NOT_FOUND;
	}
	if (object.object_type != ACPI_TYPE_INTEGER)
		return B_BAD_TYPE;

	*_value = object.integer.integer;
	return B_OK;
}


static bool
is_host_bridge(const char* path)
{
	static const char* kIDs[] = { "PNP0A03", "PNP0A08" };
	char* hid = NULL;
	char* cids[8] = {};
	if (sACPI->get_device_info(path, &hid, cids, B_COUNT_OF(cids), NULL,
			NULL) != B_OK) {
		return false;
	}

	bool found = false;
	for (size_t i = 0; i < B_COUNT_OF(kIDs); i++) {
		if (hid != NULL && strcmp(hid, kIDs[i]) == 0)
			found = true;
		for (size_t j = 0; j < B_COUNT_OF(cids); j++) {
			if (cids[j] != NULL && strcmp(cids[j], kIDs[i]) == 0)
				found = true;
		}
	}

	free(hid);
	for (size_t j = 0; j < B_COUNT_OF(cids); j++)
		free(cids[j]);
	return found;
}


/*!	Finds the domain and the root bus of the host bridge \a handle.
*/
static status_t
host_bridge_bus(acpi_handle handle, uint8* _domain, uint8* _bus)
{
	uint64 busNumber = 0;
	evaluate_integer(handle, "_BBN", &busNumber);

	// Our domains are numbered in the order the host bridges were
	// found, not by _SEG: look for the one that has this bus.
	for (uint8 domain = 0; domain < gPCI->DomainCount(); domain++) {
		if (gPCI->FindBus(domain, busNumber) != NULL) {
			*_domain = domain;
			*_bus = busNumber;
			return B_OK;
		}
	}
	return B_ENTRY_NOT_FOUND;
}


/*!	Finds the PCI bus that the device described by the ACPI object \a path
	is on: the bus of a host bridge, or the secondary bus of a PCI bridge.
*/
static status_t
find_bus_of(const char* path, int32 depth, uint8* _domain, uint8* _bus)
{
	if (depth > MAX_BRIDGE_DEPTH)
		return B_BAD_VALUE;

	char parentPath[256];
	strlcpy(parentPath, path, sizeof(parentPath));
	char* last = strrchr(parentPath, '.');
	if (last == NULL)
		return B_ENTRY_NOT_FOUND;
	*last = '\0';

	acpi_handle parent;
	if (sACPI->get_handle(NULL, parentPath, &parent) != B_OK)
		return B_ENTRY_NOT_FOUND;

	if (is_host_bridge(parentPath))
		return host_bridge_bus(parent, _domain, _bus);

	// the parent must be a PCI bridge
	uint64 address;
	if (evaluate_integer(parent, "_ADR", &address) != B_OK)
		return B_ENTRY_NOT_FOUND;

	uint8 domain, bus;
	status_t status = find_bus_of(parentPath, depth + 1, &domain, &bus);
	if (status != B_OK)
		return status;

	PCIDev* bridge = gPCI->FindDevice(domain, bus, address >> 16,
		address & 0xffff);
	if (bridge == NULL || bridge->child == NULL)
		return B_ENTRY_NOT_FOUND;

	*_domain = domain;
	*_bus = bridge->child->bus;
	return B_OK;
}


static void
eject_slot(acpi_handle handle)
{
	acpi_object_type argument;
	argument.object_type = ACPI_TYPE_INTEGER;
	argument.integer.integer = 1;
	acpi_objects arguments = { 1, &argument };

	status_t status = sACPI->evaluate_method(handle, "_EJ0", &arguments,
		NULL);

	char path[256];
	acpi_data buffer = { sizeof(path), path };
	if (sACPI->ns_handle_to_pathname(handle, &buffer) != B_OK)
		strlcpy(path, "?", sizeof(path));
	HP_INFO("%s._EJ0: %s\n", path, strerror(status));
}


/*!	Reads the host bridges from ACPI: their bus numbers, from the bus
	number range in their _CRS, or else from their _BBN up to 255, and
	whether their root bus is in the PCI tree.
*/
static void
read_host_bridges()
{
	pci_host_bridge* bridges
		= new(std::nothrow) pci_host_bridge[PCI_ACPI_MAX_HOST_BRIDGES];
	if (bridges == NULL)
		return;
	int32 count = pci_acpi_get_host_bridges(bridges,
		PCI_ACPI_MAX_HOST_BRIDGES);

	for (int32 i = 0; i < count; i++) {
		hotplug_host_bridge& bridge = sHostBridges[sHostBridgeCount++];
		strlcpy(bridge.path, bridges[i].path, sizeof(bridge.path));
		bridge.segment = bridges[i].segment;
		bridge.base_bus = bridges[i].base_bus;
		bridge.busses = bridges[i].busses;
		bridge.known = false;
		bridge.domain = 0;
		bridge.osc_control = 0;

		// Our domains are numbered in the order the controllers were
		// found, not by _SEG: look for the one that has this bus.
		for (uint8 domain = 0; domain < gPCI->DomainCount(); domain++) {
			PCIBus* bus = gPCI->FindBus(domain, bridge.base_bus);
			if (bus != NULL && bus->parent == NULL) {
				bridge.known = true;
				bridge.domain = domain;
				break;
			}
		}

		HP_INFO("%s: segment %" B_PRIu64 ", busses %u-%u%s\n", bridge.path,
			bridge.segment, bridge.busses.first, bridge.busses.last,
			bridge.known ? "" : ", not in the PCI tree");
	}

	delete[] bridges;
}


/*!	Returns the host bridge of the root bus that \a bus is on or behind, or
	NULL if ACPI does not know it.
*/
static hotplug_host_bridge*
host_bridge_of(PCIBus* bus)
{
	PCIBus* root = PCI::RootBusOf(bus);
	for (int32 i = 0; i < sHostBridgeCount; i++) {
		if (sHostBridges[i].known && sHostBridges[i].domain == root->domain
			&& sHostBridges[i].base_bus == root->bus) {
			return &sHostBridges[i];
		}
	}
	return NULL;
}


/*!	Asks the firmware for native PCIe hot plug control through the _OSC
	method of each host bridge (PCI Firmware Specification 3.3, 4.5), and
	remembers what it granted. The OS has to ask for control of the PCIe
	capability structure as well.
*/
static void
negotiate_hotplug_control()
{
	// 33DB4D5B-1FF7-401C-9657-7441C03DD766, in the byte order of ToUUID
	static const uint8 kPCIHostBridgeUUID[16] = {
		0x5b, 0x4d, 0xdb, 0x33, 0xf7, 0x1f, 0x1c, 0x40,
		0x96, 0x57, 0x74, 0x41, 0xc0, 0x3d, 0xd7, 0x66
	};

	for (int32 i = 0; i < sHostBridgeCount; i++) {
		hotplug_host_bridge& bridge = sHostBridges[i];
		const char* path = bridge.path;
		acpi_handle handle;
		if (!bridge.known || sACPI->get_handle(NULL, path, &handle) != B_OK)
			continue;

		uint32 capabilities[3] = {
			0,
			OSC_SUPPORT_EXT_CONFIG | OSC_SUPPORT_MSI,
			OSC_CONTROL_NATIVE_HOTPLUG | OSC_CONTROL_SHPC_HOTPLUG
				| OSC_CONTROL_PCIE_CAPABILITY
		};
		acpi_object_type arguments[4];
		arguments[0].object_type = ACPI_TYPE_BUFFER;
		arguments[0].buffer.length = sizeof(kPCIHostBridgeUUID);
		arguments[0].buffer.buffer = (void*)kPCIHostBridgeUUID;
		arguments[1].object_type = ACPI_TYPE_INTEGER;
		arguments[1].integer.integer = 1;
		arguments[2].object_type = ACPI_TYPE_INTEGER;
		arguments[2].integer.integer = B_COUNT_OF(capabilities);
		arguments[3].object_type = ACPI_TYPE_BUFFER;
		arguments[3].buffer.length = sizeof(capabilities);
		arguments[3].buffer.buffer = capabilities;
		acpi_objects argumentList = { B_COUNT_OF(arguments), arguments };

		// the result buffer follows the object in the same memory
		union {
			acpi_object_type object;
			uint8 space[sizeof(acpi_object_type) + 64];
		} result;
		if (sACPI->evaluate_object(handle, "_OSC", &argumentList,
				&result.object, sizeof(result)) != B_OK) {
			HP_INFO("%s: no _OSC, the firmware keeps hot plug control\n",
				path);
			continue;
		}
		if (result.object.object_type != ACPI_TYPE_BUFFER
			|| result.object.buffer.length < sizeof(capabilities)) {
			HP_INFO("%s: _OSC returned no capabilities\n", path);
			continue;
		}

		uint32 returned[3];
		memcpy(returned, result.object.buffer.buffer, sizeof(returned));
		if ((returned[0] & OSC_RESULT_ERRORS) != 0) {
			HP_INFO("%s: _OSC failed: 0x%" B_PRIx32 "\n", path, returned[0]);
			continue;
		}

		bridge.osc_control = returned[2];
		uint32 native = OSC_CONTROL_NATIVE_HOTPLUG
			| OSC_CONTROL_PCIE_CAPABILITY;
		HP_INFO("%s: _OSC granted control 0x%" B_PRIx32 " (asked for 0x%"
			B_PRIx32 "): %s PCIe hot plug, %s\n", path, returned[2],
			capabilities[2],
			(returned[2] & native) == native ? "native" : "ACPI",
			(returned[2] & OSC_CONTROL_SHPC_HOTPLUG) != 0
				? "SHPC" : "no SHPC");
	}
}


//	#pragma mark - device nodes


static device_node*
domain_root_node(uint8 domain)
{
	domain_data* data = gPCI->_GetDomainData(domain);
	return data != NULL ? data->root_node : NULL;
}


/*!	Unregisters the device nodes of \a device. Its drivers are told that the
	device is gone, and are uninitialized once nobody uses them.
*/
static void
unregister_device_nodes(PCIDev* device)
{
	device_node* root = domain_root_node(device->domain);
	if (root == NULL)
		return;

	device_attr attrs[] = {
		{ B_PCI_DEVICE_DOMAIN, B_UINT8_TYPE, { .ui8 = device->domain }},
		{ B_PCI_DEVICE_BUS, B_UINT8_TYPE, { .ui8 = device->bus }},
		{ B_PCI_DEVICE_DEVICE, B_UINT8_TYPE, { .ui8 = device->device }},
		{ B_PCI_DEVICE_FUNCTION, B_UINT8_TYPE, { .ui8 = device->function }},
		{}
	};

	// Unregistering a node that was already unregistered does nothing, so
	// this also gets past such nodes that are still around.
	device_node* node = NULL;
	while (gDeviceManager->get_next_child_node(root, attrs, &node) == B_OK)
		gDeviceManager->unregister_node(node);
}


/*!	Registers the device nodes of \a device and of everything behind it,
	if it is a bridge. Their drivers are looked for right away.
*/
static status_t
register_device_nodes(PCIDev* device)
{
	status_t status = pci_register_device_node(
		domain_root_node(device->domain), device, 0);
	if (status != B_OK) {
		HP_INFO("registering %02x:%02x.%u failed: %s\n", device->bus,
			device->device, device->function, strerror(status));
		return status;
	}

	if (device->child != NULL) {
		for (PCIDev* child = device->child->child; child != NULL;
				child = child->next) {
			register_device_nodes(child);
		}
	}
	return B_OK;
}


//	#pragma mark - adding and removing devices


/*!	Returns whether bus number \a number is used behind \a bus: by one of
	the bridges on it, from its secondary up to its subordinate bus, which
	includes the spare numbers it was given.
*/
static bool
bus_number_used(PCIBus* bus, uint32 number)
{
	if (gPCI->FindBus(bus->domain, number) != NULL)
		return true;

	for (PCIDev* device = bus->child; device != NULL; device = device->next) {
		if (device->child == NULL)
			continue;

		uint32 secondary = device->child->bus;
		uint32 subordinate = gPCI->ReadConfig(device, PCI_subordinate_bus, 1);
		if (number >= secondary && number <= subordinate)
			return true;
	}
	return false;
}


/*!	Finds bus numbers for a bridge that appeared on \a bus: the first range
	of numbers within those of the bridge of \a bus that no bridge on \a bus
	uses. The numbers of a bridge are free again once it is deleted.
*/
static status_t
find_bus_numbers(PCIBus* bus, uint8* _first, uint8* _last)
{
	PCIDev* bridge = bus->parent;
	if (bridge == NULL)
		return B_NOT_SUPPORTED;

	uint8 subordinate = gPCI->ReadConfig(bridge, PCI_subordinate_bus, 1);
	for (uint32 first = bus->bus + 1; first <= subordinate; first++) {
		if (bus_number_used(bus, first))
			continue;

		uint32 last = first;
		while (last < subordinate && !bus_number_used(bus, last + 1))
			last++;
		*_first = first;
		*_last = last;
		return B_OK;
	}
	return B_BUSY;
}


static void
log_added(PCIDev* device, int32 depth)
{
	HP_INFO("added %02x:%02x.%u, %04x:%04x, class %02x:%02x:%02x%s\n",
		device->bus, device->device, device->function, device->info.vendor_id,
		device->info.device_id, device->info.class_base,
		device->info.class_sub, device->info.class_api,
		depth > 0 ? " (behind a hot added bridge)" : "");

	if (device->child != NULL) {
		for (PCIDev* child = device->child->child; child != NULL;
				child = child->next) {
			log_added(child, depth + 1);
		}
	}
}


/*!	Sets up the hot plug controllers of the hot added bridge \a bridge, and
	of the bridges behind it.
*/
static void
set_up_shpc(PCIDev* bridge)
{
	shpc_hotplug_bridge_added(bridge);

	for (PCIDev* child = bridge->child->child; child != NULL;
			child = child->next) {
		if (child->child != NULL)
			set_up_shpc(child);
	}
}


static void
bridge_added(PCIDev* bridge)
{
	set_up_shpc(bridge);
	pcie_hotplug_bridge_added(bridge);
		// this also sets up the ports behind it, which may add devices
}


/*!	Deletes \a device, which is not in the tree, and everything behind it.
*/
static void
delete_unlinked_device(PCIDev* device)
{
	if (device->child != NULL) {
		while (PCIDev* child = device->child->child) {
			device->child->child = child->next;
			delete_unlinked_device(child);
		}
	}
	gPCI->HotplugDeleteDevice(device);
}


static void
add_device(PCIBus* bus, uint8 deviceNumber, uint8 function)
{
	uint8 headerType = gPCI->ReadConfig(bus->domain, bus->bus, deviceNumber,
		function, PCI_header_type, 1) & PCI_header_type_mask;
	if (headerType != PCI_header_type_generic
		&& headerType != PCI_header_type_PCI_to_PCI_bridge) {
		HP_INFO("%02x:%02x.%u: header type %u is not supported\n", bus->bus,
			deviceNumber, function, headerType);
		return;
	}

	uint8 firstBus = 0, lastBus = 0;
	if (headerType == PCI_header_type_PCI_to_PCI_bridge) {
		status_t status = find_bus_numbers(bus, &firstBus, &lastBus);
		if (status == B_BUSY && bus->child == NULL) {
			// The firmware left the port the bridge was plugged into no
			// spare bus numbers; as nothing else is behind it, it can be
			// given new ones.
			// within the bus numbers of its host bridge, and out of those
			// of the others
			hotplug_host_bridge* own = host_bridge_of(bus);
			pci_bus_range excluded[PCI_ACPI_MAX_HOST_BRIDGES];
			int32 excludedCount = 0;
			for (int32 i = 0; i < sHostBridgeCount; i++) {
				hotplug_host_bridge& other = sHostBridges[i];
				if (&other == own || (own != NULL
						? other.segment != own->segment : other.known)) {
					continue;
				}
				excluded[excludedCount++] = other.busses;
			}
			status = gPCI->HotplugRenumberBus(bus, excluded, excludedCount,
				own != NULL ? own->busses.last : 255, &firstBus, &lastBus);
		}
		if (status != B_OK) {
			PCIDev* above = bus->parent;
			HP_INFO("%02x:%02x.%u: no bus numbers for a bridge: %s. The "
				"bridge above it, %02x:%02x.%u, needs spare bus numbers from "
				"the firmware, or from the bridge above it; on QEMU, set its "
				"bus-reserve property (for example -device "
				"pcie-root-port,bus-reserve=3)\n", bus->bus, deviceNumber,
				function, strerror(status), above != NULL ? above->bus : 0,
				above != NULL ? above->device : 0,
				above != NULL ? above->function : 0);
			return;
		}
	}

	PCIDev* device = gPCI->HotplugCreateDevice(bus, deviceNumber, function);
	if (device == NULL)
		return;

	if (headerType == PCI_header_type_PCI_to_PCI_bridge) {
		uint8 subordinateBus;
		status_t status = gPCI->HotplugConfigureBridge(device, firstBus,
			lastBus, &subordinateBus);
		if (status != B_OK) {
			HP_INFO("setting up the bridge %02x:%02x.%u failed: %s\n",
				device->bus, device->device, device->function,
				strerror(status));
			delete_unlinked_device(device);
			return;
		}
	}

	log_added(device, 0);

	gPCI->HotplugLinkDevice(device);

	// Without B_FIND_CHILD_ON_DEMAND, its driver is looked for right away.
	// The nodes behind a bridge are registered only after its own was.
	if (register_device_nodes(device) != B_OK) {
		gPCI->HotplugUnlinkDevice(device);
		delete_unlinked_device(device);
		return;
	}

	if (device->child != NULL)
		bridge_added(device);
}


/*!	Starts removing \a device, and everything behind it if it is a bridge.
	\a ejectHandle is the ACPI slot to eject, or \a slot the native hot plug
	slot to turn off, once all of its functions are gone, if any.
*/
static void
remove_device(PCIDev* device, acpi_handle ejectHandle, hotplug_slot* slot)
{
	{
		MutexLocker locker(sLock);
		if (device->removing) {
			if (ejectHandle != NULL)
				device->eject_handle = ejectHandle;
			if (slot != NULL)
				device->native_slot = slot;
			return;
		}
		if (sRemovalCount == B_COUNT_OF(sRemovals)) {
			HP_INFO("too many removals at once, ignoring %02x:%02x.%u\n",
				device->bus, device->device, device->function);
			return;
		}
		device->removing = true;
		device->eject_handle = ejectHandle;
		device->native_slot = slot;
		sRemovals[sRemovalCount++] = device;
	}

	// depth first: the devices behind a bridge go before it
	if (device->child != NULL) {
		for (PCIDev* child = device->child->child; child != NULL;
				child = child->next) {
			remove_device(child, NULL, NULL);
		}
	}

	HP_INFO("removing %02x:%02x.%u\n", device->bus, device->device,
		device->function);
	unregister_device_nodes(device);
}


static bool
slot_is_empty(PCIBus* bus, uint8 deviceNumber)
{
	for (uint8 function = 0; function < FUNCTIONS_PER_DEVICE; function++) {
		if (gPCI->FindDevice(bus->domain, bus->bus, deviceNumber, function)
				!= NULL) {
			return false;
		}
	}
	return true;
}


/*!	Takes the devices that were unregistered, whose driver is gone, and that
	have nothing behind them anymore out of the tree. Ejects or turns off
	their slots once they are empty.
*/
static void
finish_removals()
{
	bool progress = true;
	while (progress) {
		progress = false;

		PCIDev* device = NULL;
		{
			MutexLocker locker(sLock);
			for (uint32 index = 0; index < sRemovalCount; index++) {
				PCIDev* candidate = sRemovals[index];
				if (candidate->driver_initialized
					|| (candidate->child != NULL
						&& candidate->child->child != NULL)) {
					continue;
				}

				device = candidate;
				sRemovals[index] = sRemovals[--sRemovalCount];
				break;
			}
		}
		if (device == NULL)
			break;
		progress = true;

		PCIBus* bus = device->parent;
		uint8 deviceNumber = device->device;
		acpi_handle ejectHandle = device->eject_handle;
		hotplug_slot* slot = device->native_slot;

		HP_INFO("removed %02x:%02x.%u\n", device->bus, device->device,
			device->function);
		gPCI->HotplugUnlinkDevice(device);
		if (device->child != NULL) {
			// its hot plug controller goes first
			shpc_hotplug_bridge_removed(device);
			pcie_hotplug_bridge_removed(device);
		}
		gPCI->HotplugDeleteDevice(device);

		bool empty = slot_is_empty(bus, deviceNumber);
		if (ejectHandle != NULL && empty)
			eject_slot(ejectHandle);
		if (slot != NULL && empty)
			slot->emptied(slot);
	}
}


/*!	Compares the functions of a slot with what the tree has: adds the new
	ones, and removes those that are gone.
*/
static void
check_slot(PCIBus* bus, uint8 deviceNumber)
{
	uint8 functionCount = 1;
	uint16 vendor = gPCI->ReadConfig(bus->domain, bus->bus, deviceNumber, 0,
		PCI_vendor_id, 2);
	if (vendor != 0xffff
		&& (gPCI->ReadConfig(bus->domain, bus->bus, deviceNumber, 0,
			PCI_header_type, 1) & PCI_multifunction) != 0) {
		functionCount = FUNCTIONS_PER_DEVICE;
	}

	for (uint8 function = 0; function < FUNCTIONS_PER_DEVICE; function++) {
		bool present = false;
		if (vendor != 0xffff && function < functionCount) {
			present = gPCI->ReadConfig(bus->domain, bus->bus, deviceNumber,
				function, PCI_vendor_id, 2) != 0xffff;
		}

		PCIDev* device = gPCI->FindDevice(bus->domain, bus->bus,
			deviceNumber, function);
		if (device != NULL && !present) {
			// surprise removal: the device is gone already
			remove_device(device, NULL, NULL);
		} else if (device == NULL && present)
			add_device(bus, deviceNumber, function);
	}
}


static void
eject_request(PCIBus* bus, uint8 deviceNumber, acpi_handle handle)
{
	bool found = false;
	for (uint8 function = 0; function < FUNCTIONS_PER_DEVICE; function++) {
		PCIDev* device = gPCI->FindDevice(bus->domain, bus->bus,
			deviceNumber, function);
		if (device == NULL)
			continue;

		found = true;
		remove_device(device, handle, NULL);
	}

	// nothing of ours in it: it can go right away
	if (!found)
		eject_slot(handle);
}


static void
handle_notify(acpi_handle handle, uint32 value)
{
	char path[256];
	acpi_data buffer = { sizeof(path), path };
	if (sACPI->ns_handle_to_pathname(handle, &buffer) != B_OK)
		return;

	// only PCI devices have an address; other objects are not ours
	uint64 address;
	if (evaluate_integer(handle, "_ADR", &address) != B_OK)
		return;

	uint8 domain, busNumber;
	if (find_bus_of(path, 0, &domain, &busNumber) != B_OK) {
		HP_TRACE("%s for %s: not on a PCI bus\n", notify_name(value), path);
		return;
	}

	PCIBus* bus = gPCI->FindBus(domain, busNumber);
	if (bus == NULL)
		return;

	uint8 deviceNumber = address >> 16;
	uint16 function = address & 0xffff;
	if (deviceNumber >= DEVICES_PER_BUS)
		return;

	HP_INFO("%s for %s (%02x:%02x)\n", notify_name(value), path, busNumber,
		deviceNumber);

	switch (value) {
		case ACPI_NOTIFY_BUS_CHECK:
		{
			// a bus check on a bridge is about everything below it
			PCIDev* bridge = gPCI->FindDevice(domain, busNumber, deviceNumber,
				function == 0xffff ? 0 : function);
			if (bridge != NULL && bridge->child != NULL) {
				for (uint8 i = 0; i < DEVICES_PER_BUS; i++)
					check_slot(bridge->child, i);
				break;
			}
			check_slot(bus, deviceNumber);
			break;
		}

		case ACPI_NOTIFY_DEVICE_CHECK:
			check_slot(bus, deviceNumber);
			break;

		case ACPI_NOTIFY_EJECT_REQUEST:
			eject_request(bus, deviceNumber, handle);
			break;
	}
}


//	#pragma mark - hot plug thread


static status_t
hotplug_thread(void*)
{
	// native PCIe hot plug, if the firmware lets us
	pcie_hotplug_init();
	bigtime_t timeout = pcie_hotplug_handle_events();
	bigtime_t shpcTimeout = shpc_hotplug_handle_events();
	if (shpcTimeout < timeout)
		timeout = shpcTimeout;
	finish_removals();

	while (true) {
		hotplug_event* event;
		{
			ConditionVariableEntry entry;
			sCondition.Add(&entry);

			MutexLocker locker(sLock);
			bool work = sFirstEvent != NULL || sCheckRemovals
				|| atomic_get_and_set(&sWakeUps, 0) != 0;
			locker.Unlock();

			if (!work && (timeout == B_INFINITE_TIMEOUT
					|| timeout > system_time())) {
				if (timeout == B_INFINITE_TIMEOUT)
					entry.Wait();
				else
					entry.Wait(B_ABSOLUTE_TIMEOUT, timeout);
			}

			locker.Lock();
			atomic_set(&sWakeUps, 0);
			event = sFirstEvent;
			if (event != NULL) {
				sFirstEvent = event->next;
				if (sFirstEvent == NULL)
					sLastEvent = NULL;
			}
			sCheckRemovals = false;
		}

		if (event != NULL) {
			handle_notify(event->handle, event->value);
			free(event);
		}

		// native hot plug controllers: their interrupts, and timeouts
		timeout = pcie_hotplug_handle_events();
		bigtime_t shpcTimeout = shpc_hotplug_handle_events();
		if (shpcTimeout < timeout)
			timeout = shpcTimeout;

		// also after an event: its devices may not have had a driver
		finish_removals();
	}

	return B_OK;
}


static void
acpi_notify(acpi_handle device, uint32 value, void* context)
{
	if (value != ACPI_NOTIFY_BUS_CHECK && value != ACPI_NOTIFY_DEVICE_CHECK
		&& value != ACPI_NOTIFY_EJECT_REQUEST) {
		return;
	}

	hotplug_event* event = (hotplug_event*)malloc(sizeof(hotplug_event));
	if (event == NULL) {
		HP_INFO("out of memory, %s lost\n", notify_name(value));
		return;
	}
	event->next = NULL;
	event->handle = device;
	event->value = value;

	MutexLocker locker(sLock);
	if (sLastEvent != NULL)
		sLastEvent->next = event;
	else
		sFirstEvent = event;
	sLastEvent = event;
	sCondition.NotifyAll();
}


//	#pragma mark - for native hot plug


/*!	Wakes up the hot plug thread. Can be called from interrupt handlers.
*/
void
pci_hotplug_wake_up()
{
	atomic_set(&sWakeUps, 1);
	sCondition.NotifyAll();
}


void
pci_hotplug_check_slot(PCIBus* bus, uint8 deviceNumber)
{
	check_slot(bus, deviceNumber);
}


/*!	Starts removing all functions of a slot, and everything behind them;
	\a slot is turned off once they are gone.
*/
void
pci_hotplug_remove_slot(PCIBus* bus, uint8 deviceNumber, hotplug_slot* slot)
{
	bool found = false;
	for (uint8 function = 0; function < FUNCTIONS_PER_DEVICE; function++) {
		PCIDev* device = gPCI->FindDevice(bus->domain, bus->bus,
			deviceNumber, function);
		if (device == NULL)
			continue;

		found = true;
		remove_device(device, NULL, slot);
	}

	if (!found)
		slot->emptied(slot);
}


/*!	Returns whether the OS controls native PCIe hot plug on the root bus
	that \a bus is on or behind. Without ACPI, nobody else can.
*/
bool
pci_hotplug_native_control(PCIBus* bus)
{
	if (sACPI == NULL)
		return true;

	hotplug_host_bridge* bridge = host_bridge_of(bus);
	uint32 needed = OSC_CONTROL_NATIVE_HOTPLUG | OSC_CONTROL_PCIE_CAPABILITY;
	return bridge != NULL && (bridge->osc_control & needed) == needed;
}


/*!	Returns whether the OS controls the Standard Hot-Plug Controllers on the
	root bus that \a bus is on or behind.
*/
bool
pci_hotplug_shpc_control(PCIBus* bus)
{
	if (sACPI == NULL)
		return true;

	hotplug_host_bridge* bridge = host_bridge_of(bus);
	return bridge != NULL
		&& (bridge->osc_control & OSC_CONTROL_SHPC_HOTPLUG) != 0;
}


//	#pragma mark - API


static uint64
settings_number(void* handle, const char* name, uint64 defaultValue)
{
	const char* value = get_driver_parameter(handle, name, NULL, NULL);
	if (value == NULL)
		return defaultValue;
	return strtoull(value, NULL, 0);
}


/*!	Reads what hot added bridges get beyond what is behind them from the
	"pci" driver settings (~/config/settings/kernel/drivers/pci):
		hotplug_bus_reserve			spare bus numbers (2)
		hotplug_bus_reserve_max		at most, also when the bridge asks (16)
		hotplug_memory_reserve		memory window, bytes (1 MB)
		hotplug_io_reserve			I/O window, bytes (4 KB)
	These apply to bridges that devices can be hot plugged behind, unless
	their resource reserve capability says otherwise.
*/
static void
read_settings()
{
	hotplug_reserve reserve = gPCI->HotplugReserve();

	void* handle = load_driver_settings("pci");
	if (handle != NULL) {
		reserve.busses = min_c(settings_number(handle, "hotplug_bus_reserve",
			reserve.busses), 255);
		reserve.busses_max = min_c(settings_number(handle,
			"hotplug_bus_reserve_max", reserve.busses_max), 255);
		reserve.memory = settings_number(handle, "hotplug_memory_reserve",
			reserve.memory);
		reserve.io = settings_number(handle, "hotplug_io_reserve",
			reserve.io);
		unload_driver_settings(handle);
	}

	gPCI->SetHotplugReserve(reserve);
	HP_INFO("hot added bridges get %" B_PRIu32 " spare busses (at most %"
		B_PRIu32 "), 0x%" B_PRIx64 " bytes of memory and 0x%" B_PRIx64
		" of I/O\n", reserve.busses, reserve.busses_max, reserve.memory,
		reserve.io);
}


/*!	Starts handling hot plug notifications; called once the devices that are
	present have been registered. Without ACPI, only native PCIe hot plug
	ports are used.
*/
void
pci_hotplug_init()
{
	{
		MutexLocker locker(sLock);
		if (sInitialized)
			return;
		sInitialized = true;
		sCondition.Init(&sCondition, "pci hotplug");
	}

	read_settings();

	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&sACPI) != B_OK)
		sACPI = NULL;
	else {
		read_host_bridges();
		negotiate_hotplug_control();
	}

	thread_id thread = spawn_kernel_thread(&hotplug_thread, "pci hotplug",
		B_NORMAL_PRIORITY, NULL);
	if (thread < 0) {
		if (sACPI != NULL)
			put_module(B_ACPI_MODULE_NAME);
		sACPI = NULL;
		return;
	}
	resume_thread(thread);

	if (sACPI == NULL)
		return;

	if (sACPI->install_notify_handler(ACPI_ROOT_OBJECT, ACPI_SYSTEM_NOTIFY,
			&acpi_notify, NULL) != B_OK) {
		HP_INFO("could not install the ACPI notify handler\n");
		return;
	}
	HP_TRACE("listening to ACPI hot plug notifications\n");
}


void
pci_hotplug_driver_initialized(PCIDev* device)
{
	MutexLocker locker(sLock);
	device->driver_initialized = true;
}


void
pci_hotplug_driver_uninitialized(PCIDev* device)
{
	MutexLocker locker(sLock);
	device->driver_initialized = false;
	if (device->removing) {
		sCheckRemovals = true;
		sCondition.NotifyAll();
	}
}

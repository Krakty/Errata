/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	ACPI based PCI hot plug.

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
*/


#include <new>
#include <stdlib.h>
#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <condition_variable.h>
#include <lock.h>
#include <util/AutoLock.h>

#include "pci.h"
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
static hotplug_event* sFirstEvent;
static hotplug_event* sLastEvent;
static bool sCheckRemovals;
static bool sInitialized;

// devices whose node was unregistered; only the hot plug thread uses it
static PCIDev* sRemovals[DEVICES_PER_BUS * FUNCTIONS_PER_DEVICE];
static uint32 sRemovalCount;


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

	if (is_host_bridge(parentPath)) {
		uint64 busNumber = 0;
		evaluate_integer(parent, "_BBN", &busNumber);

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


//	#pragma mark - adding and removing devices


static void
add_device(PCIBus* bus, uint8 deviceNumber, uint8 function)
{
	uint8 headerType = gPCI->ReadConfig(bus->domain, bus->bus, deviceNumber,
		function, PCI_header_type, 1) & PCI_header_type_mask;
	if (headerType != PCI_header_type_generic) {
		// a bridge would need bus numbers, and its children resources
		HP_INFO("%02x:%02x.%u: header type %u is not supported\n", bus->bus,
			deviceNumber, function, headerType);
		return;
	}

	PCIDev* device = gPCI->HotplugCreateDevice(bus, deviceNumber, function);
	if (device == NULL)
		return;

	HP_INFO("added %02x:%02x.%u, %04x:%04x, class %02x:%02x:%02x\n", device->bus,
		device->device, device->function, device->info.vendor_id,
		device->info.device_id, device->info.class_base,
		device->info.class_sub, device->info.class_api);

	gPCI->HotplugLinkDevice(device);

	// Without B_FIND_CHILD_ON_DEMAND, its driver is looked for right away.
	status_t status = pci_register_device_node(
		domain_root_node(device->domain), device, 0);
	if (status != B_OK) {
		HP_INFO("registering %02x:%02x.%u failed: %s\n", device->bus,
			device->device, device->function, strerror(status));
		gPCI->HotplugUnlinkDevice(device);
		gPCI->HotplugDeleteDevice(device);
	}
}


/*!	Starts removing \a device. \a ejectHandle is the slot to eject once all
	of its functions are gone, if any.
*/
static void
remove_device(PCIDev* device, acpi_handle ejectHandle)
{
	{
		MutexLocker locker(sLock);
		if (device->removing) {
			if (ejectHandle != NULL)
				device->eject_handle = ejectHandle;
			return;
		}
		if (sRemovalCount == B_COUNT_OF(sRemovals)) {
			HP_INFO("too many removals at once, ignoring %02x:%02x.%u\n",
				device->bus, device->device, device->function);
			return;
		}
		device->removing = true;
		device->eject_handle = ejectHandle;
		sRemovals[sRemovalCount++] = device;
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


/*!	Takes the devices that were unregistered and whose driver is gone out of
	the tree, and ejects their slots once they are empty.
*/
static void
finish_removals()
{
	uint32 index = 0;
	while (true) {
		PCIDev* device;
		{
			MutexLocker locker(sLock);
			while (index < sRemovalCount
				&& sRemovals[index]->driver_initialized) {
				index++;
			}
			if (index == sRemovalCount)
				return;

			device = sRemovals[index];
			sRemovals[index] = sRemovals[--sRemovalCount];
		}

		PCIBus* bus = device->parent;
		uint8 deviceNumber = device->device;
		acpi_handle ejectHandle = device->eject_handle;

		HP_INFO("removed %02x:%02x.%u\n", device->bus, device->device,
			device->function);
		gPCI->HotplugUnlinkDevice(device);
		gPCI->HotplugDeleteDevice(device);

		if (ejectHandle != NULL && slot_is_empty(bus, deviceNumber))
			eject_slot(ejectHandle);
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
			remove_device(device, NULL);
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
		remove_device(device, handle);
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
	while (true) {
		hotplug_event* event;
		{
			MutexLocker locker(sLock);
			while (sFirstEvent == NULL && !sCheckRemovals) {
				ConditionVariableEntry entry;
				sCondition.Add(&entry);
				locker.Unlock();
				entry.Wait();
				locker.Lock();
			}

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


//	#pragma mark - API


/*!	Starts handling hot plug notifications; called once the devices that are
	present have been registered. Without ACPI, there is no hot plug.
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

	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&sACPI) != B_OK) {
		sACPI = NULL;
		return;
	}

	thread_id thread = spawn_kernel_thread(&hotplug_thread, "pci hotplug",
		B_NORMAL_PRIORITY, NULL);
	if (thread < 0) {
		put_module(B_ACPI_MODULE_NAME);
		sACPI = NULL;
		return;
	}
	resume_thread(thread);

	if (sACPI->install_notify_handler(ACPI_ROOT_OBJECT, ACPI_SYSTEM_NOTIFY,
			&acpi_notify, NULL) != B_OK) {
		// The thread stays; it has nothing to do.
		HP_INFO("could not install the notify handler\n");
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

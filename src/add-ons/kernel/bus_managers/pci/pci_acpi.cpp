/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Reads the PCI host bridges from the ACPI namespace (PCI Firmware
	Specification 3.3, 4.1.1; ACPI 6.5, 6.5.5 and 6.5.6): their segment,
	their root bus, and the bus numbers and memory and I/O windows of their
	_CRS. Used to find the root busses that the PCI controller does not
	know about (a QEMU pxb-pcie, say), and the bus numbers that hot plug
	may use.
*/


#include "pci_acpi.h"

#include <string.h>

#include <ACPI.h>
#include <acpi.h>
#include <KernelExport.h>


static status_t
evaluate_integer(acpi_module_info* acpi, acpi_handle handle, const char* name,
	uint64* _value)
{
	acpi_object_type object;
	if (acpi->evaluate_object(handle, name, NULL, &object, sizeof(object))
			!= B_OK) {
		return B_ENTRY_NOT_FOUND;
	}
	if (object.object_type != ACPI_TYPE_INTEGER)
		return B_BAD_TYPE;

	*_value = object.integer.integer;
	return B_OK;
}


struct crs_context {
	pci_host_bridge*	bridge;
	bool				has_bus_range;
};


template<typename T> static bool
decode_address(const T& resource, uint64* _minimum, uint64* _length)
{
	uint64 minimum = resource.address.minimum;
	uint64 maximum = resource.address.maximum;
	uint64 length = resource.address.address_length;

	if (length == 0) {
		if (maximum < minimum)
			return false;
		length = maximum - minimum + 1;
	} else if (resource.maxAddress_fixed && maximum >= minimum
		&& length != maximum - minimum + 1) {
		// the maximum wins over an inconsistent length
		length = maximum - minimum + 1;
	}

	*_minimum = minimum;
	*_length = length;
	return true;
}


static acpi_status
crs_callback(acpi_resource* resource, void* _context)
{
	crs_context* context = (crs_context*)_context;
	pci_host_bridge* bridge = context->bridge;

	uint64 minimum, length, translation;
	uint8 addressType = 0;
	switch (resource->type) {
		case ACPI_RESOURCE_TYPE_ADDRESS16:
			if (!decode_address(resource->data.address16, &minimum, &length))
				return B_OK;
			translation
				= resource->data.address16.address.translation_offset;
			break;
		case ACPI_RESOURCE_TYPE_ADDRESS32:
			if (!decode_address(resource->data.address32, &minimum, &length))
				return B_OK;
			translation
				= resource->data.address32.address.translation_offset;
			addressType = PCI_address_type_32;
			break;
		case ACPI_RESOURCE_TYPE_ADDRESS64:
			if (!decode_address(resource->data.address64, &minimum, &length))
				return B_OK;
			translation
				= resource->data.address64.address.translation_offset;
			addressType = PCI_address_type_64;
			break;
		default:
			return B_OK;
	}

	// only what the host bridge decodes for the busses below it
	if (resource->data.address.producer_consumer != 0 /* producer */)
		return B_OK;

	switch (resource->data.address.resource_type) {
		case 0:
		case 1:
		{
			if (bridge->range_count >= PCI_ACPI_MAX_RANGES)
				return B_OK;
			pci_resource_range& range = bridge->ranges[bridge->range_count++];
			range = {};
			if (resource->data.address.resource_type == 0) {
				range.type = B_IO_MEMORY;
				if (resource->data.address.info.mem.caching
						== 3 /* prefetchable */) {
					addressType |= PCI_address_prefetchable;
				}
			} else
				range.type = B_IO_PORT;
			range.address_type = addressType;
			range.pci_address = minimum;
			range.host_address = minimum + translation;
			range.size = length;
			break;
		}

		case 2:
			// the bus number range
			if (minimum > 255)
				return B_OK;
			bridge->busses.first = minimum;
			bridge->busses.last = min_c(minimum + length - 1, 255);
			context->has_bus_range = true;
			break;
	}

	return B_OK;
}


static bool
read_host_bridge(acpi_module_info* acpi, const char* path,
	pci_host_bridge& bridge)
{
	acpi_handle handle;
	if (acpi->get_handle(NULL, path, &handle) != B_OK)
		return false;

	memset(&bridge, 0, sizeof(bridge));
	strlcpy(bridge.path, path, sizeof(bridge.path));
	evaluate_integer(acpi, handle, "_SEG", &bridge.segment);

	uint64 baseBus = 0;
	bool hasBaseBus = evaluate_integer(acpi, handle, "_BBN", &baseBus)
		== B_OK;

	crs_context context = { &bridge, false };
	acpi->walk_resources(handle, (char*)"_CRS", &crs_callback, &context);

	if (hasBaseBus)
		bridge.base_bus = min_c(baseBus, 255);
	else if (context.has_bus_range)
		bridge.base_bus = bridge.busses.first;

	if (!context.has_bus_range) {
		bridge.busses.first = bridge.base_bus;
		bridge.busses.last = 255;
	}
	return true;
}


/*!	Fills \a bridges with the PCI host bridges of the ACPI namespace, and
	returns how many there are, at most \a maxCount. Returns 0 without ACPI.
*/
int32
pci_acpi_get_host_bridges(pci_host_bridge* bridges, int32 maxCount)
{
	acpi_module_info* acpi;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return 0;

	// A PCI Express host bridge (PNP0A08) normally has the ID of a PCI one
	// (PNP0A03) as its compatible ID; one that does not is found by its own.
	static const char* kIDs[] = { "PNP0A08", "PNP0A03" };

	int32 count = 0;
	char path[256];
	for (size_t id = 0; id < B_COUNT_OF(kIDs); id++) {
		for (uint32 index = 0; count < maxCount
				&& acpi->get_device(kIDs[id], index, path, sizeof(path))
					== B_OK;
				index++) {
			bool known = false;
			for (int32 i = 0; i < count; i++) {
				if (strncmp(bridges[i].path, path, sizeof(bridges[i].path) - 1)
						== 0) {
					known = true;
				}
			}
			if (!known && read_host_bridge(acpi, path, bridges[count]))
				count++;
		}
	}

	put_module(B_ACPI_MODULE_NAME);
	return count;
}

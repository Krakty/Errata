/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef PCI_ACPI_H
#define PCI_ACPI_H


#include <bus/PCI.h>

#include "pci.h"


#define PCI_ACPI_MAX_HOST_BRIDGES	16
#define PCI_ACPI_MAX_RANGES			16


/*!	An ACPI PCI host bridge (PNP0A03 or PNP0A08), from its _SEG, _BBN and
	_CRS methods.
*/
struct pci_host_bridge {
	char				path[64];
		// the ACPI path, for the log
	uint64				segment;
	uint8				base_bus;
		// the root bus: _BBN, or else the first bus of the range
	pci_bus_range		busses;
		// the bus number range of the _CRS, or else base_bus to 255
	pci_resource_range	ranges[PCI_ACPI_MAX_RANGES];
	int32				range_count;
		// the memory and I/O windows the host bridge decodes
};


int32	pci_acpi_get_host_bridges(pci_host_bridge* bridges, int32 maxCount);


#endif	// PCI_ACPI_H

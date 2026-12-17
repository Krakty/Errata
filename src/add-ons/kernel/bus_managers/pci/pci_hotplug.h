/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef PCI_HOTPLUG_H
#define PCI_HOTPLUG_H


#include <device_manager.h>


struct PCIBus;
struct PCIDev;
struct pcie_slot;


void		pci_hotplug_init();

void		pci_hotplug_driver_initialized(PCIDev* device);
void		pci_hotplug_driver_uninitialized(PCIDev* device);

// pci_root.cpp
status_t	pci_register_device_node(device_node* rootNode, PCIDev* device,
				uint32 flags);

// pci_hotplug.cpp, for the hot plug thread only
void		pci_hotplug_wake_up();
void		pci_hotplug_check_slot(PCIBus* bus, uint8 deviceNumber);
void		pci_hotplug_remove_slot(PCIBus* bus, uint8 deviceNumber,
				pcie_slot* slot);
bool		pci_hotplug_native_control(uint8 domain);

// pcie_hotplug.cpp, for the hot plug thread only
void		pcie_hotplug_init();
bigtime_t	pcie_hotplug_handle_events();
void		pcie_hotplug_slot_emptied(pcie_slot* slot);


#endif	// PCI_HOTPLUG_H

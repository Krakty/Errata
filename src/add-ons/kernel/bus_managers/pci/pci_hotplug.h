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


/*!	A slot of a native hot plug controller: a PCIe port (pcie_hotplug.cpp),
	or a Standard Hot-Plug Controller (shpc_hotplug.cpp).
*/
struct hotplug_slot {
	void		(*emptied)(hotplug_slot* slot);
		// called once all functions of the card in the slot are gone
};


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
				hotplug_slot* slot);
bool		pci_hotplug_native_control(uint8 domain);
bool		pci_hotplug_shpc_control(uint8 domain);

// pcie_hotplug.cpp, for the hot plug thread only
void		pcie_hotplug_init();
bigtime_t	pcie_hotplug_handle_events();
void		pcie_hotplug_bridge_added(PCIDev* bridge);
void		pcie_hotplug_bridge_removed(PCIDev* bridge);

// shpc_hotplug.cpp, for the hot plug thread only
bigtime_t	shpc_hotplug_handle_events();
void		shpc_hotplug_bridge_added(PCIDev* bridge);
void		shpc_hotplug_bridge_removed(PCIDev* bridge);


#endif	// PCI_HOTPLUG_H

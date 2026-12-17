/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef PCI_HOTPLUG_H
#define PCI_HOTPLUG_H


#include <device_manager.h>


struct PCIDev;


void		pci_hotplug_init();

void		pci_hotplug_driver_initialized(PCIDev* device);
void		pci_hotplug_driver_uninitialized(PCIDev* device);

// pci_root.cpp
status_t	pci_register_device_node(device_node* rootNode, PCIDev* device,
				uint32 flags);


#endif	// PCI_HOTPLUG_H

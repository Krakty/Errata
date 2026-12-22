/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Native PCIe hot plug.

	A Root Port or a Switch Downstream Port whose PCI Express Capabilities
	register says "Slot Implemented", and whose Slot Capabilities register
	says "Hot-Plug Capable", is a hot plug controller (PCI Express Base
	Specification, 6.7 and 7.5.3). It is used when the firmware granted the
	OS native hot plug control through _OSC, or when there is no ACPI.

	The port reports through its Slot Status register:
	- Presence Detect Changed: a card was put in or taken out;
	- Data Link Layer State Changed: the link came up or went down;
	- Attention Button Pressed: the user asks for the card to be turned on
	  or off; there are 5 seconds to change one's mind, during which the
	  Power Indicator blinks;
	- MRL Sensor Changed and Power Fault Detected, which are logged.
	Each enabled event raises the hot plug interrupt of the port, through
	MSI-X, MSI, or INTx. The interrupt handler acknowledges the events and
	wakes up the hot plug thread, which does everything else.

	Writes to Slot Control are commands; unless the port says "No Command
	Completed Support", the next command has to wait until Command Completed
	is set. That is polled for: the Command Completed interrupt is not used.

	Adding a card: the slot is powered on, the Power Indicator blinks until
	the link is up, 100 ms later the functions behind the port are added,
	and the Power Indicator goes on. Removing it: its functions are removed
	(see pci_hotplug.cpp), and once they are all gone the slot is powered
	off and the Power Indicator goes off.

	The ports present at boot are looked for when the hot plug thread
	starts. The Downstream Ports of a hot added switch are set up once the
	switch is added, and are let go of before it is deleted.
*/


#include <new>
#include <stdio.h>
#include <string.h>

#include <KernelExport.h>
#include <util/AutoLock.h>

#include "pci.h"
#include "pci_hotplug.h"
#include "pci_private.h"


#define HP_INFO(x...) dprintf("PCI: pciehp: " x)


// PCI Express Capability structure (PCI Express Base Specification, 7.5.3)
#define PCIE_CAPABILITIES				0x02
#define 	PCIE_CAP_TYPE_MASK			0x00f0
#define 	PCIE_CAP_TYPE_ROOT_PORT		0x0040
#define 	PCIE_CAP_TYPE_DOWNSTREAM	0x0060
#define 	PCIE_CAP_SLOT_IMPLEMENTED	0x0100
#define 	PCIE_CAP_IRQ_SHIFT			9
#define 	PCIE_CAP_IRQ_MASK			0x1f
#define PCIE_LINK_CAPABILITIES			0x0c
#define 	PCIE_LINKCAP_DLLLA_REPORTING	(1 << 20)
#define PCIE_LINK_STATUS				0x12
#define 	PCIE_LINKSTA_DLLLA			(1 << 13)
#define PCIE_SLOT_CAPABILITIES			0x14
#define 	PCIE_SLOTCAP_ABP			(1 << 0)	// attention button
#define 	PCIE_SLOTCAP_PCP			(1 << 1)	// power controller
#define 	PCIE_SLOTCAP_MRLSP			(1 << 2)	// MRL sensor
#define 	PCIE_SLOTCAP_AIP			(1 << 3)	// attention indicator
#define 	PCIE_SLOTCAP_PIP			(1 << 4)	// power indicator
#define 	PCIE_SLOTCAP_HPS			(1 << 5)	// hot plug surprise
#define 	PCIE_SLOTCAP_HPC			(1 << 6)	// hot plug capable
#define 	PCIE_SLOTCAP_EIP			(1 << 17)	// electromech. interlock
#define 	PCIE_SLOTCAP_NCCS			(1 << 18)	// no command completed
#define 	PCIE_SLOTCAP_PSN_SHIFT		19
#define PCIE_SLOT_CONTROL				0x18
#define 	PCIE_SLOTCTL_ABPE			(1 << 0)
#define 	PCIE_SLOTCTL_PFDE			(1 << 1)
#define 	PCIE_SLOTCTL_MRLSCE			(1 << 2)
#define 	PCIE_SLOTCTL_PDCE			(1 << 3)
#define 	PCIE_SLOTCTL_CCIE			(1 << 4)
#define 	PCIE_SLOTCTL_HPIE			(1 << 5)
#define 	PCIE_SLOTCTL_AIC_MASK		(3 << 6)
#define 	PCIE_SLOTCTL_AIC_ON			(1 << 6)
#define 	PCIE_SLOTCTL_AIC_BLINK		(2 << 6)
#define 	PCIE_SLOTCTL_AIC_OFF		(3 << 6)
#define 	PCIE_SLOTCTL_PIC_MASK		(3 << 8)
#define 	PCIE_SLOTCTL_PIC_ON			(1 << 8)
#define 	PCIE_SLOTCTL_PIC_BLINK		(2 << 8)
#define 	PCIE_SLOTCTL_PIC_OFF		(3 << 8)
#define 	PCIE_SLOTCTL_PCC_OFF		(1 << 10)	// power controller control
#define 	PCIE_SLOTCTL_DLLSCE			(1 << 12)
#define PCIE_SLOT_STATUS				0x1a
#define 	PCIE_SLOTSTA_ABP			(1 << 0)
#define 	PCIE_SLOTSTA_PFD			(1 << 1)
#define 	PCIE_SLOTSTA_MRLSC			(1 << 2)
#define 	PCIE_SLOTSTA_PDC			(1 << 3)
#define 	PCIE_SLOTSTA_CC				(1 << 4)
#define 	PCIE_SLOTSTA_MRLSS			(1 << 5)	// MRL open
#define 	PCIE_SLOTSTA_PDS			(1 << 6)	// card present
#define 	PCIE_SLOTSTA_DLLSC			(1 << 8)

#define SLOT_EVENTS		(PCIE_SLOTSTA_ABP | PCIE_SLOTSTA_PFD \
	| PCIE_SLOTSTA_MRLSC | PCIE_SLOTSTA_PDC | PCIE_SLOTSTA_DLLSC)

// Timing (PCI Express Base Specification 6.7.1.5, 6.6.1, 6.7.3.3)
#define ATTENTION_BUTTON_DELAY		5000000		// to cancel a button press
#define COMMAND_TIMEOUT				1000000
#define LINK_UP_TIMEOUT				1000000
#define CONFIGURATION_DELAY			100000		// after the link is up
#define POLL_INTERVAL				1000000		// without an interrupt


enum slot_state {
	SLOT_OFF,
	SLOT_ON,
	SLOT_BUTTON_PRESSED,	// to be turned off, unless the button is pressed
							// again in time
	SLOT_REMOVING			// waiting for its devices to go
};


struct pcie_slot : hotplug_slot {
	pcie_slot*	next;
	PCIDev*		port;
	uint8		capability;
	uint32		capabilities;		// Slot Capabilities
	bool		link_reporting;
	uint16		event_mask;			// the events that were enabled
	int32		vector;				// -1 if polled
	int32		events;				// acknowledged by the interrupt handler
	slot_state	state;
	bigtime_t	button_timeout;
	bool		command_timed_out;
};


static pcie_slot* sSlots;


static inline uint16
slot_read16(pcie_slot* slot, uint16 offset)
{
	return gPCI->ReadConfig(slot->port, slot->capability + offset, 2);
}


static inline void
slot_write16(pcie_slot* slot, uint16 offset, uint16 value)
{
	gPCI->WriteConfig(slot->port, slot->capability + offset, 2, value);
}


static const char*
slot_name(pcie_slot* slot)
{
	static char name[32];
		// only the hot plug thread uses it
	snprintf(name, sizeof(name), "%02x:%02x.%u slot %" B_PRIu32,
		slot->port->bus, slot->port->device, slot->port->function,
		slot->capabilities >> PCIE_SLOTCAP_PSN_SHIFT);
	return name;
}


/*!	Changes the bits \a mask of Slot Control to \a value, and waits for the
	port to complete the command.
*/
static void
slot_command(pcie_slot* slot, uint16 value, uint16 mask)
{
	uint16 control = slot_read16(slot, PCIE_SLOT_CONTROL);
	uint16 newControl = (control & ~mask) | (value & mask);
	if (newControl == control)
		return;

	slot_write16(slot, PCIE_SLOT_CONTROL, newControl);

	if ((slot->capabilities & PCIE_SLOTCAP_NCCS) != 0)
		return;

	bigtime_t timeout = system_time() + COMMAND_TIMEOUT;
	while (true) {
		uint16 status = slot_read16(slot, PCIE_SLOT_STATUS);
		if ((status & PCIE_SLOTSTA_CC) != 0) {
			slot_write16(slot, PCIE_SLOT_STATUS, PCIE_SLOTSTA_CC);
			return;
		}
		if (system_time() > timeout)
			break;
		snooze(1000);
	}

	// some ports do not complete commands that change nothing they act on
	if (!slot->command_timed_out) {
		HP_INFO("%s: command 0x%04x did not complete\n", slot_name(slot),
			newControl);
	}
	slot->command_timed_out = true;
}


static void
set_power_indicator(pcie_slot* slot, uint16 value)
{
	if ((slot->capabilities & PCIE_SLOTCAP_PIP) != 0)
		slot_command(slot, value, PCIE_SLOTCTL_PIC_MASK);
}


static void
set_attention_indicator(pcie_slot* slot, uint16 value)
{
	if ((slot->capabilities & PCIE_SLOTCAP_AIP) != 0)
		slot_command(slot, value, PCIE_SLOTCTL_AIC_MASK);
}


static bool
link_active(pcie_slot* slot)
{
	return slot->link_reporting
		&& (slot_read16(slot, PCIE_LINK_STATUS) & PCIE_LINKSTA_DLLLA) != 0;
}


static bool
card_present(pcie_slot* slot)
{
	return (slot_read16(slot, PCIE_SLOT_STATUS) & PCIE_SLOTSTA_PDS) != 0
		|| link_active(slot);
}


static bool
slot_powered(pcie_slot* slot)
{
	return (slot->capabilities & PCIE_SLOTCAP_PCP) == 0
		|| (slot_read16(slot, PCIE_SLOT_CONTROL) & PCIE_SLOTCTL_PCC_OFF) == 0;
}


/*!	Turns the slot off, and its indicators with it. Done in one command:
	some ports (QEMU's among them) take turning off the power and the Power
	Indicator together as the moment the card may go.
*/
static void
power_off(pcie_slot* slot)
{
	uint16 value = 0, mask = 0;
	if ((slot->capabilities & PCIE_SLOTCAP_PCP) != 0) {
		value |= PCIE_SLOTCTL_PCC_OFF;
		mask |= PCIE_SLOTCTL_PCC_OFF;
	}
	if ((slot->capabilities & PCIE_SLOTCAP_PIP) != 0) {
		value |= PCIE_SLOTCTL_PIC_OFF;
		mask |= PCIE_SLOTCTL_PIC_MASK;
	}
	if (mask != 0)
		slot_command(slot, value, mask);

	slot->state = SLOT_OFF;
	HP_INFO("%s: powered off\n", slot_name(slot));
}


/*!	Powers the slot on, waits for the link to come up, and adds the
	functions of the card.
*/
static void
power_on(pcie_slot* slot)
{
	HP_INFO("%s: powering on\n", slot_name(slot));
	set_power_indicator(slot, PCIE_SLOTCTL_PIC_BLINK);
	if ((slot->capabilities & PCIE_SLOTCAP_PCP) != 0)
		slot_command(slot, 0, PCIE_SLOTCTL_PCC_OFF);

	if (slot->link_reporting) {
		bigtime_t timeout = system_time() + LINK_UP_TIMEOUT;
		while (!link_active(slot) && system_time() < timeout)
			snooze(10000);
		if (!link_active(slot)) {
			HP_INFO("%s: the link did not come up\n", slot_name(slot));
			set_attention_indicator(slot, PCIE_SLOTCTL_AIC_ON);
			power_off(slot);
			return;
		}
	} else {
		// without Data Link Layer Link Active reporting, the port can only
		// be given time
		snooze(LINK_UP_TIMEOUT);
	}
	snooze(CONFIGURATION_DELAY);

	// The port forwards memory requests, and requests of its devices
	// (DMA and MSI) upstream, only with these.
	uint16 command = gPCI->ReadConfig(slot->port, PCI_command, 2);
	uint16 newCommand = command | PCI_command_memory | PCI_command_master;
	if (newCommand != command)
		gPCI->WriteConfig(slot->port, PCI_command, 2, newCommand);

	slot->state = SLOT_ON;
	set_attention_indicator(slot, PCIE_SLOTCTL_AIC_OFF);
	set_power_indicator(slot, PCIE_SLOTCTL_PIC_ON);

	// the device behind a downstream port is device 0
	pci_hotplug_check_slot(slot->port->child, 0);
}


static void
remove_card(pcie_slot* slot)
{
	slot->state = SLOT_REMOVING;
	set_power_indicator(slot, PCIE_SLOTCTL_PIC_BLINK);
	pci_hotplug_remove_slot(slot->port->child, 0, slot);
}


/*!	All functions of the card in the slot are gone.
*/
static void
slot_emptied(hotplug_slot* _slot)
{
	pcie_slot* slot = static_cast<pcie_slot*>(_slot);
	if (slot->state != SLOT_REMOVING)
		return;

	power_off(slot);
}


static int32
slot_interrupt(void* data)
{
	pcie_slot* slot = (pcie_slot*)data;

	uint16 handled = 0;
	for (int i = 0; i < 8; i++) {
		uint16 status = slot_read16(slot, PCIE_SLOT_STATUS);
		if (status == 0xffff)
			break;

		// With MSI, there is a new message only when no event is pending:
		// acknowledge until there is none.
		uint16 events = status & slot->event_mask;
		if (events == 0)
			break;

		slot_write16(slot, PCIE_SLOT_STATUS, events);
		handled |= events;
	}

	if (handled == 0)
		return B_UNHANDLED_INTERRUPT;

	atomic_or(&slot->events, handled);
	pci_hotplug_wake_up();
	return B_HANDLED_INTERRUPT;
}


/*!	Sets up the hot plug interrupt of the port: the vector of the message
	that the PCI Express Capabilities register names, or INTx.
*/
static status_t
setup_interrupt(pcie_slot* slot)
{
	PCIDev* port = slot->port;
	uint32 message = (slot_read16(slot, PCIE_CAPABILITIES)
		>> PCIE_CAP_IRQ_SHIFT) & PCIE_CAP_IRQ_MASK;

	// A port sends its own messages upstream only with Bus Master Enable.
	gPCI->WriteConfig(port, PCI_command, 2,
		gPCI->ReadConfig(port, PCI_command, 2) | PCI_command_master);

	uint32 vector;
	if (gPCI->GetMSIXCount(port) > message
		&& gPCI->ConfigureMSIX(port, message + 1, &vector) == B_OK) {
		if (gPCI->EnableMSIX(port) == B_OK) {
			slot->vector = vector + message;
			return install_io_interrupt_handler(slot->vector, &slot_interrupt,
				slot, 0);
		}
		gPCI->UnconfigureMSI(port);
	}

	uint32 count = 1;
	while (count <= message)
		count <<= 1;
	if (gPCI->GetMSICount(port) >= count
		&& gPCI->ConfigureMSI(port, count, &vector) == B_OK) {
		if (gPCI->EnableMSI(port) == B_OK) {
			slot->vector = vector + message;
			return install_io_interrupt_handler(slot->vector, &slot_interrupt,
				slot, 0);
		}
		gPCI->UnconfigureMSI(port);
	}

	uint8 line = port->info.u.h1.interrupt_line;
	if (port->info.u.h1.interrupt_pin == 0 || line == 0 || line == 0xff)
		return B_NOT_SUPPORTED;

	gPCI->WriteConfig(port, PCI_command, 2,
		gPCI->ReadConfig(port, PCI_command, 2) & ~PCI_command_int_disable);
	slot->vector = line;
	return install_io_interrupt_handler(line, &slot_interrupt, slot, 0);
}


static void
free_interrupt(pcie_slot* slot)
{
	if (slot->vector < 0)
		return;

	remove_io_interrupt_handler(slot->vector, &slot_interrupt, slot);

	PCIDev* port = slot->port;
	if (port->msix.configured_count != 0 || port->msi.configured_count != 0) {
		gPCI->DisableMSI(port);
		gPCI->UnconfigureMSI(port);
	}
	slot->vector = -1;
}


static void
init_slot(PCIDev* port, uint8 capability)
{
	pcie_slot* slot = new(std::nothrow) pcie_slot;
	if (slot == NULL)
		return;

	memset(slot, 0, sizeof(*slot));
	slot->emptied = &slot_emptied;
	slot->port = port;
	slot->capability = capability;
	slot->capabilities = gPCI->ReadConfig(port,
		capability + PCIE_SLOT_CAPABILITIES, 4);
	slot->link_reporting = (gPCI->ReadConfig(port,
		capability + PCIE_LINK_CAPABILITIES, 4)
			& PCIE_LINKCAP_DLLLA_REPORTING) != 0;
	slot->vector = -1;

	// no interrupts until the slot is set up, and no stale events
	slot_command(slot, 0, PCIE_SLOTCTL_HPIE | PCIE_SLOTCTL_CCIE
		| PCIE_SLOTCTL_ABPE | PCIE_SLOTCTL_PFDE | PCIE_SLOTCTL_MRLSCE
		| PCIE_SLOTCTL_PDCE | PCIE_SLOTCTL_DLLSCE);
	slot_write16(slot, PCIE_SLOT_STATUS, SLOT_EVENTS | PCIE_SLOTSTA_CC);

	status_t status = setup_interrupt(slot);
	if (status != B_OK) {
		HP_INFO("%s: no interrupt (%s), polling\n", slot_name(slot),
			strerror(status));
		slot->vector = -1;
	}

	const char* interrupt = "polled";
	if (slot->vector >= 0) {
		interrupt = port->msix.configured_count != 0 ? "MSI-X"
			: port->msi.configured_count != 0 ? "MSI" : "INTx";
	}
	uint32 caps = slot->capabilities;
	HP_INFO("%s: capabilities 0x%08" B_PRIx32 ":%s%s%s%s%s%s%s%s, link "
		"reporting %s, interrupt %s %" B_PRId32 "\n", slot_name(slot), caps,
		(caps & PCIE_SLOTCAP_ABP) != 0 ? " button" : "",
		(caps & PCIE_SLOTCAP_PCP) != 0 ? " power" : "",
		(caps & PCIE_SLOTCAP_MRLSP) != 0 ? " MRL" : "",
		(caps & PCIE_SLOTCAP_AIP) != 0 ? " attention-indicator" : "",
		(caps & PCIE_SLOTCAP_PIP) != 0 ? " power-indicator" : "",
		(caps & PCIE_SLOTCAP_HPS) != 0 ? " surprise" : "",
		(caps & PCIE_SLOTCAP_EIP) != 0 ? " interlock" : "",
		(caps & PCIE_SLOTCAP_NCCS) != 0 ? " no-command-completed" : "",
		slot->link_reporting ? "yes" : "no", interrupt, slot->vector);

	// what the firmware left us
	bool present = card_present(slot);
	bool hasDevices = port->child != NULL && port->child->child != NULL;
	if (hasDevices) {
		slot->state = SLOT_ON;
		set_power_indicator(slot, PCIE_SLOTCTL_PIC_ON);
	} else if (present) {
		// not enumerated at boot, possibly because it was off
		power_on(slot);
	} else if (slot_powered(slot) || (caps & PCIE_SLOTCAP_PCP) == 0) {
		power_off(slot);
	}

	slot->event_mask = PCIE_SLOTSTA_PDC;
	uint16 control = PCIE_SLOTCTL_PDCE | PCIE_SLOTCTL_HPIE;
	if ((caps & PCIE_SLOTCAP_ABP) != 0) {
		slot->event_mask |= PCIE_SLOTSTA_ABP;
		control |= PCIE_SLOTCTL_ABPE;
	}
	if ((caps & PCIE_SLOTCAP_PCP) != 0) {
		slot->event_mask |= PCIE_SLOTSTA_PFD;
		control |= PCIE_SLOTCTL_PFDE;
	}
	if ((caps & PCIE_SLOTCAP_MRLSP) != 0) {
		slot->event_mask |= PCIE_SLOTSTA_MRLSC;
		control |= PCIE_SLOTCTL_MRLSCE;
	}
	if (slot->link_reporting) {
		slot->event_mask |= PCIE_SLOTSTA_DLLSC;
		control |= PCIE_SLOTCTL_DLLSCE;
	}
	if (slot->vector < 0)
		control &= ~PCIE_SLOTCTL_HPIE;
	slot_command(slot, control, control);

	slot->next = sSlots;
	sSlots = slot;
}


/*!	Sets up the slot of \a port, if it is a Root Port or a Downstream Port
	with a hot plug capable slot.
*/
static void
check_port(PCIDev* port)
{
	if (port->child == NULL)
		return;

	for (pcie_slot* slot = sSlots; slot != NULL; slot = slot->next) {
		if (slot->port == port)
			return;
	}

	uint8 capability;
	if (gPCI->FindCapability(port, PCI_cap_id_pcie, &capability) != B_OK)
		return;

	uint16 flags = gPCI->ReadConfig(port, capability + PCIE_CAPABILITIES, 2);
	uint16 type = flags & PCIE_CAP_TYPE_MASK;
	uint32 slotCapabilities = gPCI->ReadConfig(port,
		capability + PCIE_SLOT_CAPABILITIES, 4);
	if ((type == PCIE_CAP_TYPE_ROOT_PORT || type == PCIE_CAP_TYPE_DOWNSTREAM)
		&& (flags & PCIE_CAP_SLOT_IMPLEMENTED) != 0
		&& (slotCapabilities & PCIE_SLOTCAP_HPC) != 0) {
		init_slot(port, capability);
	}
}


static void
find_slots(PCIBus* bus)
{
	for (PCIDev* dev = bus->child; dev != NULL; dev = dev->next) {
		if (dev->child == NULL)
			continue;

		check_port(dev);
		find_slots(dev->child);
	}
}


static void
handle_slot_events(pcie_slot* slot, uint16 events)
{
	bool wasOn = slot->state != SLOT_OFF;
	bool present = card_present(slot);

	if ((events & PCIE_SLOTSTA_PFD) != 0) {
		HP_INFO("%s: power fault\n", slot_name(slot));
		set_attention_indicator(slot, PCIE_SLOTCTL_AIC_ON);
	}
	if ((events & PCIE_SLOTSTA_MRLSC) != 0) {
		HP_INFO("%s: MRL %s\n", slot_name(slot),
			(slot_read16(slot, PCIE_SLOT_STATUS) & PCIE_SLOTSTA_MRLSS) != 0
				? "opened" : "closed");
	}

	if ((events & (PCIE_SLOTSTA_PDC | PCIE_SLOTSTA_DLLSC)) != 0) {
		HP_INFO("%s: %s%s, card %s\n", slot_name(slot),
			(events & PCIE_SLOTSTA_PDC) != 0 ? "presence changed" : "",
			(events & PCIE_SLOTSTA_DLLSC) != 0
				? ((events & PCIE_SLOTSTA_PDC) != 0
					? ", link changed" : "link changed") : "",
			present ? "present" : "gone");

		if (!present) {
			if (slot->state == SLOT_ON || slot->state == SLOT_BUTTON_PRESSED) {
				// surprise removal
				remove_card(slot);
			}
		} else if (slot->state == SLOT_OFF)
			power_on(slot);
	}

	if ((events & PCIE_SLOTSTA_ABP) != 0) {
		switch (slot->state) {
			case SLOT_OFF:
				HP_INFO("%s: attention button\n", slot_name(slot));
				if (present)
					power_on(slot);
				break;

			case SLOT_ON:
				// The button that added the card (QEMU presses it when a
				// card is plugged in) does not remove it again.
				if (!wasOn)
					break;
				HP_INFO("%s: attention button, removing the card in %d s\n",
					slot_name(slot), ATTENTION_BUTTON_DELAY / 1000000);
				slot->state = SLOT_BUTTON_PRESSED;
				slot->button_timeout = system_time() + ATTENTION_BUTTON_DELAY;
				set_power_indicator(slot, PCIE_SLOTCTL_PIC_BLINK);
				break;

			case SLOT_BUTTON_PRESSED:
				HP_INFO("%s: attention button again, keeping the card\n",
					slot_name(slot));
				slot->state = SLOT_ON;
				set_power_indicator(slot, PCIE_SLOTCTL_PIC_ON);
				break;

			case SLOT_REMOVING:
				break;
		}
	}
}


//	#pragma mark - for pci_hotplug.cpp


void
pcie_hotplug_init()
{
	for (uint8 domain = 0; domain < gPCI->DomainCount(); domain++) {
		domain_data* data = gPCI->_GetDomainData(domain);
		if (data == NULL)
			continue;

		for (PCIBus* root = data->bus; root != NULL; root = root->next_root) {
			if (pci_hotplug_native_control(root))
				find_slots(root);
		}
	}
}


/*!	Handles the events of all slots, and their timeouts. Returns when it
	needs to be called again at the latest, or B_INFINITE_TIMEOUT.
*/
bigtime_t
pcie_hotplug_handle_events()
{
	bigtime_t next = B_INFINITE_TIMEOUT;

	for (pcie_slot* slot = sSlots; slot != NULL; slot = slot->next) {
		uint16 events = atomic_get_and_set(&slot->events, 0);

		// what the interrupt handler did not see yet, or all of it when
		// polling
		uint16 status = slot_read16(slot, PCIE_SLOT_STATUS);
		if (status != 0xffff && (status & slot->event_mask) != 0) {
			slot_write16(slot, PCIE_SLOT_STATUS, status & slot->event_mask);
			events |= status & slot->event_mask;
		}

		if (events != 0)
			handle_slot_events(slot, events);

		if (slot->state == SLOT_BUTTON_PRESSED) {
			if (system_time() >= slot->button_timeout) {
				HP_INFO("%s: removing the card\n", slot_name(slot));
				remove_card(slot);
			} else if (slot->button_timeout < next)
				next = slot->button_timeout;
		}

		if (slot->vector < 0) {
			bigtime_t poll = system_time() + POLL_INTERVAL;
			if (poll < next)
				next = poll;
		}
	}

	return next;
}


/*!	Sets up the ports with hot plug slots among the hot added bridge
	\a bridge, and the bridges behind it: the Downstream Ports of a switch.
*/
void
pcie_hotplug_bridge_added(PCIDev* bridge)
{
	if (!pci_hotplug_native_control(bridge->parent))
		return;

	check_port(bridge);
	if (bridge->child != NULL)
		find_slots(bridge->child);
}


/*!	Lets go of the slot of \a bridge, which is about to be deleted.
*/
void
pcie_hotplug_bridge_removed(PCIDev* bridge)
{
	for (pcie_slot** link = &sSlots; *link != NULL; link = &(*link)->next) {
		pcie_slot* slot = *link;
		if (slot->port != bridge)
			continue;

		// no more events
		if (slot_read16(slot, PCIE_SLOT_CONTROL) != 0xffff) {
			slot_command(slot, 0, PCIE_SLOTCTL_HPIE | PCIE_SLOTCTL_CCIE
				| PCIE_SLOTCTL_ABPE | PCIE_SLOTCTL_PFDE | PCIE_SLOTCTL_MRLSCE
				| PCIE_SLOTCTL_PDCE | PCIE_SLOTCTL_DLLSCE);
		}
		free_interrupt(slot);

		HP_INFO("%s: port removed\n", slot_name(slot));
		*link = slot->next;
		delete slot;
		return;
	}
}

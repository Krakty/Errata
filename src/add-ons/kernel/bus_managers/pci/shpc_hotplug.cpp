/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Standard Hot-Plug Controllers (PCI Standard Hot-Plug Controller and
	Subsystem Specification, Revision 1.0).

	A PCI-to-PCI bridge with an SHPC capability controls the slots of its
	secondary bus: it reports cards that are put in or taken out, attention
	button presses, and power faults, and it powers slots up and down on
	command. The controllers of hot added bridges are used, when the
	firmware granted the OS SHPC control through _OSC, or when there is no
	ACPI: devices plugged in behind such a bridge later on are found
	through it.

	The registers are memory mapped, at the Base Offset (which the SHPC
	capability gives) into the first BAR of the bridge. They can also be
	reached through the capability, whose DWORD Select register picks one
	that its DWORD Data register then reads or writes; that is used only
	when there is no BAR, because not every controller (QEMU's) takes
	writes that way. Only the hot plug thread uses the registers; the
	interrupt handler just wakes it up. The Interrupt Locator register
	tells which slots have events latched; the thread acknowledges them
	until there are none left, so that a message signalled interrupt is
	sent for the next one.

	Adding a card: the slot is enabled, with the Power Indicator blinking;
	the functions on it are added a second later (the time a conventional
	PCI device may take after reset), and the Power Indicator goes on.
	Removing it: after an attention button press, there are 5 seconds to
	change one's mind, during which the Power Indicator blinks; then its
	functions are removed (see pci_hotplug.cpp), and once they are all gone
	the slot is disabled and the Power Indicator turned off, in one
	command.
*/


#include <new>
#include <stdio.h>
#include <string.h>

#include <KernelExport.h>
#include <kernel.h>

#include "pci.h"
#include "pci_hotplug.h"
#include "pci_private.h"


#define SHPC_INFO(x...) dprintf("PCI: shpc: " x)


// SHPC capability (SHPC specification, 4.1.2)
#define SHPC_CAP_DWORD_SELECT			2
#define SHPC_CAP_DWORD_DATA				4

// registers, by DWORD (SHPC specification, 4.2)
#define SHPC_BASE_OFFSET				0
#define SHPC_REGISTERS_SIZE				0x100
#define SHPC_SLOT_CONFIGURATION			3
#define 	SHPC_SLOTCFG_NSI_MASK		0x1f		// number of slots
#define 	SHPC_SLOTCFG_FDN_SHIFT		8			// first device number
#define 	SHPC_SLOTCFG_FDN_MASK		0x1f
#define 	SHPC_SLOTCFG_PSN_SHIFT		16			// physical slot number
#define 	SHPC_SLOTCFG_PSN_MASK		0x7ff
#define 	SHPC_SLOTCFG_PSN_UP			(1 << 29)
#define 	SHPC_SLOTCFG_MRLSI			(1 << 30)	// MRL sensors
#define 	SHPC_SLOTCFG_ABI			(1u << 31)	// attention buttons
#define SHPC_COMMAND					5
#define 	SHPC_COMMAND_TARGET_SHIFT	8
#define 	SHPC_STATUS_BUSY			(1 << 16)
#define 	SHPC_STATUS_MRL_OPEN		(1 << 17)
#define 	SHPC_STATUS_INVALID_COMMAND	(1 << 18)
#define 	SHPC_STATUS_INVALID_MODE	(1 << 19)
#define SHPC_INTERRUPT_LOCATOR			6
#define 	SHPC_LOCATOR_COMMAND		(1 << 0)
#define SHPC_SERR_INT_ENABLE			8
#define 	SHPC_GLOBAL_INT_MASK		(1 << 0)
#define 	SHPC_GLOBAL_SERR_MASK		(1 << 1)
#define 	SHPC_COMMAND_INT_MASK		(1 << 2)
#define 	SHPC_ARBITER_SERR_MASK		(1 << 3)
#define 	SHPC_COMMAND_DETECTED		(1 << 16)
#define 	SHPC_ARBITER_DETECTED		(1 << 17)
#define SHPC_SLOT(index)				(9 + (index))
#define 	SHPC_SLOT_STATE_MASK		0x3
#define 	SHPC_SLOT_POWERED			0x1
#define 	SHPC_SLOT_ENABLED			0x2
#define 	SHPC_SLOT_DISABLED			0x3
#define 	SHPC_SLOT_POWER_FAULT		(1 << 6)
#define 	SHPC_SLOT_MRL_OPEN			(1 << 8)
#define 	SHPC_SLOT_PRESENCE_SHIFT	10
#define 	SHPC_SLOT_PRESENCE_MASK		0x3
#define 	SHPC_SLOT_EMPTY				0x3
#define 	SHPC_EVENT_PRESENCE			(1 << 16)
#define 	SHPC_EVENT_ISOLATED_FAULT	(1 << 17)
#define 	SHPC_EVENT_BUTTON			(1 << 18)
#define 	SHPC_EVENT_MRL				(1 << 19)
#define 	SHPC_EVENT_CONNECTED_FAULT	(1 << 20)
#define 	SHPC_EVENTS					(0x1f << 16)
#define 	SHPC_MASK_SHIFT				8
		// the interrupt mask of an event is 8 bits above it
#define 	SHPC_MASKS					(0x7f << 24)
		// the interrupt and SERR masks

// commands (SHPC specification, 4.2.5.1)
#define SHPC_CMD_STATE_ENABLED			0x02
#define SHPC_CMD_STATE_DISABLED			0x03
#define SHPC_CMD_POWER_ON				(0x1 << 2)
#define SHPC_CMD_POWER_BLINK			(0x2 << 2)
#define SHPC_CMD_POWER_OFF				(0x3 << 2)
#define SHPC_CMD_ATTENTION_ON			(0x1 << 4)
#define SHPC_CMD_ATTENTION_OFF			(0x3 << 4)

#define MAX_SLOTS						31

// Timing
#define ATTENTION_BUTTON_DELAY		5000000		// to cancel a button press
#define COMMAND_TIMEOUT				2000000
#define CONFIGURATION_DELAY			1000000
	// after a conventional PCI slot comes out of reset (PCI Local Bus
	// Specification 3.0, 4.3.2, Trhfa)
#define POLL_INTERVAL				1000000		// without an interrupt


enum slot_state {
	SLOT_OFF,
	SLOT_ON,
	SLOT_BUTTON_PRESSED,	// to be turned off, unless the button is pressed
							// again in time
	SLOT_REMOVING			// waiting for its devices to go
};


struct shpc_controller;

struct shpc_slot : hotplug_slot {
	shpc_controller*	controller;
	uint8				index;			// logical slot number - 1
	uint8				device;			// on the secondary bus
	slot_state			state;
	bigtime_t			button_timeout;
};

struct shpc_controller {
	shpc_controller*	next;
	PCIDev*				bridge;
	uint8				capability;
	area_id				area;
	volatile uint32*	registers;		// NULL: through the capability
	uint32				configuration;	// Slot Configuration
	uint8				slot_count;
	int32				vector;			// -1 if polled
	shpc_slot			slots[MAX_SLOTS];
};


static shpc_controller* sControllers;


static uint32
shpc_read_config(shpc_controller* controller, uint8 dword)
{
	gPCI->WriteConfig(controller->bridge,
		controller->capability + SHPC_CAP_DWORD_SELECT, 1, dword);
	return gPCI->ReadConfig(controller->bridge,
		controller->capability + SHPC_CAP_DWORD_DATA, 4);
}


static uint32
shpc_read(shpc_controller* controller, uint8 dword)
{
	if (controller->registers != NULL)
		return controller->registers[dword];
	return shpc_read_config(controller, dword);
}


static void
shpc_write(shpc_controller* controller, uint8 dword, uint32 value)
{
	if (controller->registers != NULL) {
		controller->registers[dword] = value;
		return;
	}

	gPCI->WriteConfig(controller->bridge,
		controller->capability + SHPC_CAP_DWORD_SELECT, 1, dword);
	gPCI->WriteConfig(controller->bridge,
		controller->capability + SHPC_CAP_DWORD_DATA, 4, value);
}


/*!	Maps the registers, which are at the Base Offset into the first BAR of
	the bridge, if it is a memory BAR.
*/
static void
map_registers(shpc_controller* controller)
{
	PCIDev* bridge = controller->bridge;
	uchar flags = bridge->info.u.h1.base_register_flags[0];
	phys_addr_t address = bridge->info.u.h1.base_registers[0];
	if ((flags & PCI_address_type) == PCI_address_type_64)
		address |= (uint64)bridge->info.u.h1.base_registers[1] << 32;
	if ((flags & PCI_address_space) != 0 || address == 0)
		return;

	address += shpc_read_config(controller, SHPC_BASE_OFFSET);
	phys_addr_t pageAddress = ROUNDDOWN(address, B_PAGE_SIZE);
	size_t size = ROUNDUP(address - pageAddress + SHPC_REGISTERS_SIZE,
		B_PAGE_SIZE);

	void* mapped;
	controller->area = map_physical_memory("shpc registers", pageAddress,
		size, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&mapped);
	if (controller->area < 0)
		return;

	controller->registers = (volatile uint32*)((addr_t)mapped
		+ (address - pageAddress));
}


static const char*
slot_name(shpc_slot* slot)
{
	static char name[32];
		// only the hot plug thread uses it
	PCIDev* bridge = slot->controller->bridge;
	uint32 configuration = slot->controller->configuration;
	uint32 physical = (configuration >> SHPC_SLOTCFG_PSN_SHIFT)
		& SHPC_SLOTCFG_PSN_MASK;
	if ((configuration & SHPC_SLOTCFG_PSN_UP) != 0)
		physical += slot->index;
	else
		physical -= slot->index;
	snprintf(name, sizeof(name), "%02x:%02x.%u slot %" B_PRIu32,
		bridge->bus, bridge->device, bridge->function, physical);
	return name;
}


/*!	Has the controller run \a command on \a slot, and waits until it is
	done.
*/
static status_t
slot_command(shpc_slot* slot, uint8 command)
{
	shpc_controller* controller = slot->controller;
	shpc_write(controller, SHPC_COMMAND, command
		| ((slot->index + 1) << SHPC_COMMAND_TARGET_SHIFT));

	bigtime_t timeout = system_time() + COMMAND_TIMEOUT;
	while (true) {
		uint32 enable = shpc_read(controller, SHPC_SERR_INT_ENABLE);
		uint32 status = shpc_read(controller, SHPC_COMMAND);
		if (enable == 0xffffffff)
			return B_DEV_NOT_READY;

		if ((status & SHPC_STATUS_BUSY) == 0
			&& (enable & SHPC_COMMAND_DETECTED) != 0) {
			shpc_write(controller, SHPC_SERR_INT_ENABLE,
				(enable & ~SHPC_ARBITER_DETECTED) | SHPC_COMMAND_DETECTED);
			if ((status & (SHPC_STATUS_INVALID_COMMAND
					| SHPC_STATUS_INVALID_MODE | SHPC_STATUS_MRL_OPEN)) != 0) {
				SHPC_INFO("%s: command 0x%02x failed, status 0x%04" B_PRIx32
					"\n", slot_name(slot), command, status >> 16);
				return B_ERROR;
			}
			return B_OK;
		}
		if (system_time() > timeout)
			break;
		snooze(1000);
	}

	SHPC_INFO("%s: command 0x%02x did not complete\n", slot_name(slot),
		command);
	return B_TIMED_OUT;
}


static uint32
slot_register(shpc_slot* slot)
{
	return shpc_read(slot->controller, SHPC_SLOT(slot->index));
}


static bool
card_present(shpc_slot* slot, uint32 reg)
{
	if (((reg >> SHPC_SLOT_PRESENCE_SHIFT) & SHPC_SLOT_PRESENCE_MASK)
			== SHPC_SLOT_EMPTY) {
		return false;
	}
	return (slot->controller->configuration & SHPC_SLOTCFG_MRLSI) == 0
		|| (reg & SHPC_SLOT_MRL_OPEN) == 0;
}


static bool
slot_has_devices(shpc_slot* slot)
{
	PCIBus* bus = slot->controller->bridge->child;
	for (uint8 function = 0; function < 8; function++) {
		if (gPCI->FindDevice(bus->domain, bus->bus, slot->device, function)
				!= NULL) {
			return true;
		}
	}
	return false;
}


/*!	Disables the slot and turns its Power Indicator off, in one command:
	some controllers (QEMU's among them) take that as the moment the card
	may go.
*/
static void
power_off(shpc_slot* slot)
{
	slot_command(slot, SHPC_CMD_STATE_DISABLED | SHPC_CMD_POWER_OFF);
	slot->state = SLOT_OFF;
	SHPC_INFO("%s: disabled\n", slot_name(slot));
}


/*!	Enables the slot, and adds the functions of the card in it.
*/
static void
power_on(shpc_slot* slot)
{
	SHPC_INFO("%s: enabling\n", slot_name(slot));
	if (slot_command(slot, SHPC_CMD_STATE_ENABLED | SHPC_CMD_POWER_BLINK)
			!= B_OK) {
		slot_command(slot, SHPC_CMD_ATTENTION_ON);
		power_off(slot);
		return;
	}

	snooze(CONFIGURATION_DELAY);

	slot->state = SLOT_ON;
	slot_command(slot, SHPC_CMD_POWER_ON | SHPC_CMD_ATTENTION_OFF);
	pci_hotplug_check_slot(slot->controller->bridge->child, slot->device);
}


static void
remove_card(shpc_slot* slot)
{
	slot->state = SLOT_REMOVING;
	slot_command(slot, SHPC_CMD_POWER_BLINK);
	pci_hotplug_remove_slot(slot->controller->bridge->child, slot->device,
		slot);
}


/*!	All functions of the card in the slot are gone.
*/
static void
slot_emptied(hotplug_slot* _slot)
{
	shpc_slot* slot = static_cast<shpc_slot*>(_slot);
	if (slot->state != SLOT_REMOVING)
		return;

	power_off(slot);
}


static void
handle_slot_events(shpc_slot* slot, uint32 events, uint32 reg)
{
	bool wasOn = slot->state != SLOT_OFF;
	bool present = card_present(slot, reg);

	if ((events & (SHPC_EVENT_ISOLATED_FAULT | SHPC_EVENT_CONNECTED_FAULT))
			!= 0) {
		SHPC_INFO("%s: power fault\n", slot_name(slot));
		slot_command(slot, SHPC_CMD_ATTENTION_ON);
	}

	if ((events & (SHPC_EVENT_PRESENCE | SHPC_EVENT_MRL)) != 0) {
		SHPC_INFO("%s: %s%s, card %s\n", slot_name(slot),
			(events & SHPC_EVENT_PRESENCE) != 0 ? "presence changed" : "",
			(events & SHPC_EVENT_MRL) != 0
				? ((events & SHPC_EVENT_PRESENCE) != 0
					? ", MRL changed" : "MRL changed") : "",
			present ? "present" : "gone");

		if (!present) {
			if (slot->state == SLOT_ON || slot->state == SLOT_BUTTON_PRESSED) {
				// surprise removal
				remove_card(slot);
			}
		} else if (slot->state == SLOT_OFF)
			power_on(slot);
	}

	if ((events & SHPC_EVENT_BUTTON) != 0) {
		switch (slot->state) {
			case SLOT_OFF:
				SHPC_INFO("%s: attention button\n", slot_name(slot));
				if (present)
					power_on(slot);
				break;

			case SLOT_ON:
				// The button that came with the card (QEMU presses it when
				// a card is plugged in) does not remove it again.
				if (!wasOn)
					break;
				SHPC_INFO("%s: attention button, removing the card in %d s\n",
					slot_name(slot), ATTENTION_BUTTON_DELAY / 1000000);
				slot->state = SLOT_BUTTON_PRESSED;
				slot->button_timeout = system_time() + ATTENTION_BUTTON_DELAY;
				slot_command(slot, SHPC_CMD_POWER_BLINK);
				break;

			case SLOT_BUTTON_PRESSED:
				SHPC_INFO("%s: attention button again, keeping the card\n",
					slot_name(slot));
				slot->state = SLOT_ON;
				slot_command(slot, SHPC_CMD_POWER_ON);
				break;

			case SLOT_REMOVING:
				break;
		}
	}
}


static int32
shpc_interrupt(void* data)
{
	// the registers are the hot plug thread's
	pci_hotplug_wake_up();
	return B_HANDLED_INTERRUPT;
}


static status_t
setup_interrupt(shpc_controller* controller)
{
	PCIDev* bridge = controller->bridge;

	// a bridge sends its own messages upstream only with Bus Master Enable
	gPCI->WriteConfig(bridge, PCI_command, 2,
		gPCI->ReadConfig(bridge, PCI_command, 2) | PCI_command_master);

	uint32 vector;
	if (gPCI->GetMSICount(bridge) == 0)
		return B_NOT_SUPPORTED;

	status_t status = gPCI->ConfigureMSI(bridge, 1, &vector);
	if (status != B_OK)
		return status;

	status = gPCI->EnableMSI(bridge);
	if (status == B_OK) {
		status = install_io_interrupt_handler(vector, &shpc_interrupt,
			controller, 0);
	}
	if (status != B_OK) {
		gPCI->DisableMSI(bridge);
		gPCI->UnconfigureMSI(bridge);
		return status;
	}

	controller->vector = vector;
	return B_OK;
}


static void
free_interrupt(shpc_controller* controller)
{
	if (controller->vector < 0)
		return;

	remove_io_interrupt_handler(controller->vector, &shpc_interrupt,
		controller);
	gPCI->DisableMSI(controller->bridge);
	gPCI->UnconfigureMSI(controller->bridge);
	controller->vector = -1;
}


/*!	Masks all interrupts of the controller, and acknowledges what it has
	latched.
*/
static void
mask_interrupts(shpc_controller* controller)
{
	shpc_write(controller, SHPC_SERR_INT_ENABLE, SHPC_GLOBAL_INT_MASK
		| SHPC_GLOBAL_SERR_MASK | SHPC_COMMAND_INT_MASK
		| SHPC_ARBITER_SERR_MASK | SHPC_COMMAND_DETECTED
		| SHPC_ARBITER_DETECTED);
	for (uint8 i = 0; i < controller->slot_count; i++)
		shpc_write(controller, SHPC_SLOT(i), SHPC_MASKS | SHPC_EVENTS);
}


/*!	Takes over the slots in the state the bridge is in: what is on them was
	found when the bridge was scanned.
*/
static void
init_slot(shpc_slot* slot)
{
	uint32 reg = slot_register(slot);
	uint32 state = reg & SHPC_SLOT_STATE_MASK;

	if (slot_has_devices(slot)) {
		if (state != SHPC_SLOT_ENABLED)
			slot_command(slot, SHPC_CMD_STATE_ENABLED);
		slot->state = SLOT_ON;
		slot_command(slot, SHPC_CMD_POWER_ON | SHPC_CMD_ATTENTION_OFF);
	} else if (card_present(slot, reg)) {
		power_on(slot);
	} else if (state != SHPC_SLOT_DISABLED) {
		power_off(slot);
	}
}


static shpc_controller*
find_controller(PCIDev* bridge)
{
	for (shpc_controller* controller = sControllers; controller != NULL;
			controller = controller->next) {
		if (controller->bridge == bridge)
			return controller;
	}
	return NULL;
}


//	#pragma mark - for pci_hotplug.cpp


/*!	Sets up the Standard Hot-Plug Controller of the hot added bridge
	\a bridge, if it has one.
*/
void
shpc_hotplug_bridge_added(PCIDev* bridge)
{
	if (bridge->child == NULL || find_controller(bridge) != NULL
		|| !pci_hotplug_shpc_control(bridge->domain)) {
		return;
	}

	uint8 capability;
	if (gPCI->FindCapability(bridge, PCI_cap_id_hotplug, &capability) != B_OK)
		return;

	shpc_controller* controller = new(std::nothrow) shpc_controller;
	if (controller == NULL)
		return;

	memset(controller, 0, sizeof(*controller));
	controller->bridge = bridge;
	controller->capability = capability;
	controller->area = -1;
	controller->vector = -1;
	map_registers(controller);
	controller->configuration = shpc_read(controller,
		SHPC_SLOT_CONFIGURATION);

	uint32 configuration = controller->configuration;
	uint8 count = configuration & SHPC_SLOTCFG_NSI_MASK;
	uint8 firstDevice = (configuration >> SHPC_SLOTCFG_FDN_SHIFT)
		& SHPC_SLOTCFG_FDN_MASK;
	if (configuration == 0xffffffff || count == 0
		|| firstDevice + count > 32) {
		SHPC_INFO("%02x:%02x.%u: unusable slot configuration 0x%08" B_PRIx32
			"\n", bridge->bus, bridge->device, bridge->function,
			configuration);
		if (controller->area >= 0)
			delete_area(controller->area);
		delete controller;
		return;
	}
	controller->slot_count = count;

	for (uint8 i = 0; i < count; i++) {
		shpc_slot* slot = &controller->slots[i];
		slot->emptied = &slot_emptied;
		slot->controller = controller;
		slot->index = i;
		slot->device = firstDevice + i;
		slot->state = SLOT_OFF;
	}

	// no interrupts until the slots are set up, and no stale events
	mask_interrupts(controller);

	status_t status = setup_interrupt(controller);
	SHPC_INFO("%02x:%02x.%u: %u slots from device %u, registers %s,%s%s "
		"interrupt %s %" B_PRId32 "\n", bridge->bus, bridge->device,
		bridge->function, count, firstDevice,
		controller->registers != NULL ? "in memory" : "through the capability",
		(configuration & SHPC_SLOTCFG_ABI) != 0 ? " attention buttons," : "",
		(configuration & SHPC_SLOTCFG_MRLSI) != 0 ? " MRL sensors," : "",
		status == B_OK ? "MSI" : "polled", controller->vector);

	controller->next = sControllers;
	sControllers = controller;

	for (uint8 i = 0; i < count; i++)
		init_slot(&controller->slots[i]);

	// the events of each slot
	uint32 enabled = SHPC_EVENT_PRESENCE | SHPC_EVENT_ISOLATED_FAULT
		| SHPC_EVENT_CONNECTED_FAULT;
	if ((configuration & SHPC_SLOTCFG_ABI) != 0)
		enabled |= SHPC_EVENT_BUTTON;
	if ((configuration & SHPC_SLOTCFG_MRLSI) != 0)
		enabled |= SHPC_EVENT_MRL;
	uint32 masks = SHPC_MASKS & ~(enabled << SHPC_MASK_SHIFT);
	for (uint8 i = 0; i < count; i++)
		shpc_write(controller, SHPC_SLOT(i), masks);

	// command completion is polled for, SERR is not used
	if (controller->vector >= 0) {
		shpc_write(controller, SHPC_SERR_INT_ENABLE, SHPC_GLOBAL_SERR_MASK
			| SHPC_COMMAND_INT_MASK | SHPC_ARBITER_SERR_MASK);
	}
}


/*!	Lets go of the controller of \a bridge, which is about to be deleted.
*/
void
shpc_hotplug_bridge_removed(PCIDev* bridge)
{
	for (shpc_controller** link = &sControllers; *link != NULL;
			link = &(*link)->next) {
		shpc_controller* controller = *link;
		if (controller->bridge != bridge)
			continue;

		if (shpc_read(controller, SHPC_SERR_INT_ENABLE) != 0xffffffff)
			mask_interrupts(controller);
		free_interrupt(controller);
		if (controller->area >= 0)
			delete_area(controller->area);

		SHPC_INFO("%02x:%02x.%u: controller removed\n", bridge->bus,
			bridge->device, bridge->function);
		*link = controller->next;
		delete controller;
		return;
	}
}


/*!	Handles the events of all controllers, and their timeouts. Returns when
	it needs to be called again at the latest, or B_INFINITE_TIMEOUT.
*/
bigtime_t
shpc_hotplug_handle_events()
{
	bigtime_t next = B_INFINITE_TIMEOUT;

	for (shpc_controller* controller = sControllers; controller != NULL;
			controller = controller->next) {
		// Until no slot has events latched: with MSI, there is a new
		// message only when none is pending.
		for (int round = 0; round < 8; round++) {
			uint32 locator = shpc_read(controller, SHPC_INTERRUPT_LOCATOR);
			if (locator == 0xffffffff || (locator >> 1) == 0)
				break;

			for (uint8 i = 0; i < controller->slot_count; i++) {
				if ((locator & (1u << (i + 1))) == 0)
					continue;

				shpc_slot* slot = &controller->slots[i];
				uint32 reg = slot_register(slot);
				uint32 events = reg & SHPC_EVENTS;
				if (reg == 0xffffffff || events == 0)
					continue;

				shpc_write(controller, SHPC_SLOT(i),
					(reg & SHPC_MASKS) | events);
				handle_slot_events(slot, events, reg);
			}
		}

		for (uint8 i = 0; i < controller->slot_count; i++) {
			shpc_slot* slot = &controller->slots[i];
			if (slot->state != SLOT_BUTTON_PRESSED)
				continue;

			if (system_time() >= slot->button_timeout) {
				SHPC_INFO("%s: removing the card\n", slot_name(slot));
				remove_card(slot);
			} else if (slot->button_timeout < next)
				next = slot->button_timeout;
		}

		if (controller->vector < 0) {
			bigtime_t poll = system_time() + POLL_INTERVAL;
			if (poll < next)
				next = poll;
		}
	}

	return next;
}

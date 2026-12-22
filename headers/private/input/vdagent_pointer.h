/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VDAGENT_POINTER_H
#define _VDAGENT_POINTER_H


#include <SupportDefs.h>


/*!	The SPICE agent passes the pointer of the SPICE client to the input_server
	through this port: when the client is in "client mouse" mode, its pointer
	positions and buttons reach the guest through the agent, not through an
	emulated tablet.
*/
#define VDAGENT_POINTER_PORT_NAME	"vdagent pointer"
#define VDAGENT_POINTER_EVENT		'vdpe'


struct vdagent_pointer_event {
	float	x;			// 0 to 1, across the screen
	float	y;
	uint32	buttons;	// B_PRIMARY_MOUSE_BUTTON etc.
	int32	wheel_y;	// steps, down is positive
	int32	wheel_x;	// steps, right is positive
};


#endif	// _VDAGENT_POINTER_H

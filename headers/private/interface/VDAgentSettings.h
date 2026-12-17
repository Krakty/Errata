/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _VDAGENT_SETTINGS_H
#define _VDAGENT_SETTINGS_H


/*!	The SPICE agent (vdagent) sets the screen to the size of the viewer
	window, unless that is turned off. Screen preferences turn it off when
	the user picks a resolution, and on again with its check box.
*/
#define VDAGENT_SIGNATURE			"application/x-vnd.RenkuOS-vdagent"

// both get a reply with the bool "enabled"
#define VDAGENT_GET_AUTO_RESIZE		'vdga'
#define VDAGENT_SET_AUTO_RESIZE		'vdsa'
	// with the bool "enabled"


#endif	// _VDAGENT_SETTINGS_H

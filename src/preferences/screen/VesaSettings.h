/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VESA_SETTINGS_H
#define VESA_SETTINGS_H


#include <SupportDefs.h>


status_t update_vesa_mode_settings(const char* path, int32 width,
	int32 height, int32 depth);


#endif	// VESA_SETTINGS_H

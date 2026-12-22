/*
 * Copyright 2026, RenkuOS.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef VULKAN_VIDEO_H
#define VULKAN_VIDEO_H


extern "C" {
	#include <libavcodec/avcodec.h>
	#include <libavutil/buffer.h>
}


/*!	Vulkan Video decoding for the FFmpeg decoder: H.264, H.265, VP9 and AV1
	through FFmpeg's Vulkan hwaccel, which on RenkuOS runs on the host GPU
	through Venus.  The decoded frames are read back into system memory and
	then take the same color conversion path as software decoded ones.

	It is on by default (kVulkanVideoDefault); the environment variable
	MEDIA_VULKAN_VIDEO=0 turns it off per process.  A stream uses it when
	the Vulkan device has a decode queue for its codec, and FFmpeg checks
	the stream's profile when it sets up the session.  Every stream falls
	back to software decoding on its own: when there is no Vulkan device or
	no decode queue for the codec, when the hwaccel cannot set up a
	session for the stream, after repeated hardware decode errors, or when a
	frame cannot be read back.  MEDIA_VULKAN_VIDEO_DEBUG=1 reports to stderr
	which way each stream decodes.
*/


bool vulkan_video_enabled();
bool vulkan_video_debug();

/*!	Returns a new reference to the shared Vulkan device, creating it if
	needed, or NULL when there is none.  All decoders of a team share one
	device; it is freed when the last one releases it.
*/
AVBufferRef* acquire_vulkan_video_device();
void release_vulkan_video_device(AVBufferRef** device);

bool vulkan_video_codec_supported(AVCodecID codec);


#endif	// VULKAN_VIDEO_H

/*
 * Copyright 2026, RenkuOS.
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "VulkanVideo.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "AVCodecDecoder.h"

extern "C" {
	#include <libavutil/hwcontext.h>
	#include <libavutil/imgutils.h>
}


// Off until the stack is verified on the target; MEDIA_VULKAN_VIDEO=1
// enables it per process.
static const bool kVulkanVideoDefault = false;

// consecutive hardware decode errors before a stream goes to software
static const int32 kMaxVulkanErrors = 8;


static pthread_mutex_t sDeviceLock = PTHREAD_MUTEX_INITIALIZER;
static AVBufferRef* sDevice = NULL;
static bool sDeviceFailed = false;


static bool
env_flag(const char* name, bool defaultValue)
{
	const char* value = getenv(name);
	if (value == NULL || value[0] == '\0')
		return defaultValue;
	return strcmp(value, "0") != 0;
}


bool
vulkan_video_enabled()
{
	return env_flag("MEDIA_VULKAN_VIDEO", kVulkanVideoDefault);
}


bool
vulkan_video_debug()
{
	return env_flag("MEDIA_VULKAN_VIDEO_DEBUG", false);
}


AVBufferRef*
acquire_vulkan_video_device()
{
	pthread_mutex_lock(&sDeviceLock);
	if (sDevice == NULL && !sDeviceFailed) {
		int error = av_hwdevice_ctx_create(&sDevice, AV_HWDEVICE_TYPE_VULKAN,
			NULL, NULL, 0);
		if (error < 0) {
			// no Vulkan, or no device FFmpeg can use: do not try again for
			// every stream of this team
			sDeviceFailed = true;
			sDevice = NULL;
			syslog(LOG_NOTICE, "ffmpeg plugin: no Vulkan device for video "
				"decoding (%d)", error);
		}
	}
	AVBufferRef* device = sDevice != NULL ? av_buffer_ref(sDevice) : NULL;
	pthread_mutex_unlock(&sDeviceLock);
	return device;
}


void
release_vulkan_video_device(AVBufferRef** device)
{
	if (*device == NULL)
		return;

	pthread_mutex_lock(&sDeviceLock);
	av_buffer_unref(device);
	// the cache holds the last reference: no stream uses the device
	if (sDevice != NULL && av_buffer_get_ref_count(sDevice) == 1)
		av_buffer_unref(&sDevice);
	pthread_mutex_unlock(&sDeviceLock);
}


bool
vulkan_video_codec_supported(AVCodecID codec)
{
	switch (codec) {
		case AV_CODEC_ID_H264:
		case AV_CODEC_ID_HEVC:
		case AV_CODEC_ID_VP9:
		case AV_CODEC_ID_AV1:
			return true;
		default:
			return false;
	}
}


/*!	FFmpeg's decoder with the Vulkan hwaccel for the codec: the native one,
	which for AV1 decodes only through a hwaccel.
*/
static const AVCodec*
hwaccel_decoder(AVCodecID codec)
{
	switch (codec) {
		case AV_CODEC_ID_H264:
			return avcodec_find_decoder_by_name("h264");
		case AV_CODEC_ID_HEVC:
			return avcodec_find_decoder_by_name("hevc");
		case AV_CODEC_ID_VP9:
			return avcodec_find_decoder_by_name("vp9");
		case AV_CODEC_ID_AV1:
			return avcodec_find_decoder_by_name("av1");
		default:
			return NULL;
	}
}


/*!	Converts an NV12 frame into a new YUV420P frame with the same samples
	and properties.
*/
static int
nv12_to_yuv420p(AVFrame* dst, const AVFrame* src)
{
	dst->format = AV_PIX_FMT_YUV420P;
	dst->width = src->width;
	dst->height = src->height;
	int error = av_frame_get_buffer(dst, 0);
	if (error < 0)
		return error;
	error = av_frame_copy_props(dst, src);
	if (error < 0)
		return error;

	av_image_copy_plane(dst->data[0], dst->linesize[0], src->data[0],
		src->linesize[0], src->width, src->height);

	const int chromaWidth = (src->width + 1) / 2;
	const int chromaHeight = (src->height + 1) / 2;
	for (int y = 0; y < chromaHeight; y++) {
		const uint8_t* uv = src->data[1] + (size_t)y * src->linesize[1];
		uint8_t* u = dst->data[1] + (size_t)y * dst->linesize[1];
		uint8_t* v = dst->data[2] + (size_t)y * dst->linesize[2];
		for (int x = 0; x < chromaWidth; x++) {
			u[x] = uv[2 * x];
			v[x] = uv[2 * x + 1];
		}
	}
	return 0;
}


// #pragma mark - AVCodecDecoder


/*!	Chooses the decoder for a video stream when the WAVE511 does not take it:
	the hwaccel decoder when Vulkan Video is enabled and there is a device,
	otherwise fCodec.  AV1 decodes in software with libdav1d.
*/
const AVCodec*
AVCodecDecoder::_VulkanVideoCodec()
{
	if (fCodec->id == AV_CODEC_ID_AV1 && strcmp(fCodec->name, "libdav1d") != 0) {
		const AVCodec* dav1d = avcodec_find_decoder_by_name("libdav1d");
		if (dav1d != NULL)
			fCodec = dav1d;
	}

	if (vulkan_video_debug()) {
		fprintf(stderr, "ffmpeg plugin: %s stream, software decoder %s\n",
			avcodec_get_name(fCodec->id), fCodec->name);
	}

	if (fVulkanFailed || !vulkan_video_codec_supported(fCodec->id)
		|| !vulkan_video_enabled())
		return fCodec;

	const AVCodec* decoder = hwaccel_decoder(fCodec->id);
	if (decoder == NULL)
		return fCodec;

	if (fVulkanDevice == NULL)
		fVulkanDevice = acquire_vulkan_video_device();
	if (fVulkanDevice == NULL) {
		fVulkanFailed = true;
		return fCodec;
	}
	return decoder;
}


/*!	Lets a new video context decode through Vulkan Video when the stream
	still may.
*/
void
AVCodecDecoder::_SetUpVulkanVideoContext()
{
	if (fVulkanFailed || fVulkanDevice == NULL
		|| fContextCodec != hwaccel_decoder(fCodec->id))
		return;

	fCodecContext->hw_device_ctx = av_buffer_ref(fVulkanDevice);
	if (fCodecContext->hw_device_ctx == NULL)
		return;
	fCodecContext->opaque = this;
	fCodecContext->get_format = _GetVulkanFormat;
	// the GPU decodes; frame threads would only add latency and make the
	// get_format() fallback asynchronous
	fCodecContext->thread_count = 1;
	fVulkanChosen = false;
	fVulkanErrors = 0;
}


/*!	get_format() of a Vulkan Video context.  FFmpeg calls it again without
	AV_PIX_FMT_VULKAN when the hwaccel cannot set up a session for the
	stream (profile, level, size or format not supported, no decode queue,
	session creation failed); the stream then goes to software decoding.
*/
enum AVPixelFormat
AVCodecDecoder::_GetVulkanFormat(AVCodecContext* context,
	const enum AVPixelFormat* formats)
{
	AVCodecDecoder* decoder = (AVCodecDecoder*)context->opaque;

	if (!decoder->fVulkanFailed) {
		for (const enum AVPixelFormat* format = formats;
				*format != AV_PIX_FMT_NONE; format++) {
			if (*format == AV_PIX_FMT_VULKAN) {
				decoder->fVulkanChosen = true;
				if (vulkan_video_debug()) {
					fprintf(stderr, "ffmpeg plugin: %s %dx%d: Vulkan Video\n",
						context->codec->name, context->width,
						context->height);
				}
				return AV_PIX_FMT_VULKAN;
			}
		}
	}

	decoder->fVulkanFailed = true;
	return avcodec_default_get_format(context, formats);
}


/*!	Reads a Vulkan frame in fRawDecodedPicture back into system memory
	(NV12, or P010 for 10-bit streams) and puts it in its place.
*/
status_t
AVCodecDecoder::_DownloadVulkanFrame()
{
	if (fRawDecodedPicture->format != AV_PIX_FMT_VULKAN)
		return B_OK;

	if (fDownloadedFrame == NULL) {
		fDownloadedFrame = av_frame_alloc();
		if (fDownloadedFrame == NULL)
			return B_NO_MEMORY;
	}

	av_frame_unref(fDownloadedFrame);
	int error = av_hwframe_transfer_data(fDownloadedFrame, fRawDecodedPicture,
		0);
	if (error >= 0)
		error = av_frame_copy_props(fDownloadedFrame, fRawDecodedPicture);
	if (error < 0) {
		av_frame_unref(fDownloadedFrame);
		fVulkanFailed = true;
		return B_ERROR;
	}

	av_frame_unref(fRawDecodedPicture);
	if (fDownloadedFrame->format == AV_PIX_FMT_NV12) {
		// The software decoders give 8-bit 4:2:0 as planar YUV420P, and
		// the color conversion takes another path for NV12 with other
		// rounding.  Split the chroma plane so both paths produce the same
		// pixels.
		error = nv12_to_yuv420p(fRawDecodedPicture, fDownloadedFrame);
		av_frame_unref(fDownloadedFrame);
		if (error < 0) {
			fVulkanFailed = true;
			return B_ERROR;
		}
	} else
		av_frame_move_ref(fRawDecodedPicture, fDownloadedFrame);
	return B_OK;
}


/*!	Replaces the Vulkan Video context by a software one for the rest of the
	stream.  The packet being decoded can be sent again to the new context.
*/
status_t
AVCodecDecoder::_FallBackToSoftwareDecoding(const char* reason)
{
	syslog(LOG_NOTICE, "ffmpeg plugin: %s stream decodes in software: %s",
		fCodec->name, reason);
	if (vulkan_video_debug()) {
		fprintf(stderr, "ffmpeg plugin: %s: software decoding (%s)\n",
			fCodec->name, reason);
	}

	fVulkanFailed = true;
	if (fCodecContext != NULL) {
		fCodecContext->extradata = NULL;
			// fExtraData, which is ours
		avcodec_free_context(&fCodecContext);
	}
	av_frame_unref(fRawDecodedPicture);
	release_vulkan_video_device(&fVulkanDevice);

	// the software frames come in another pixel format
#if USE_SWS_FOR_COLOR_SPACE_CONVERSION
	if (fSwsContext != NULL)
		sws_freeContext(fSwsContext);
	fSwsContext = NULL;
#else
	fFormatConversionFunc = NULL;
#endif

	status_t status = _AllocateCodecContext(fCodec);
	if (status != B_OK)
		return status;
	_ApplyEssentialVideoContainerPropertiesToContext();
	if (avcodec_open2(fCodecContext, fCodec, NULL) < 0)
		return B_ERROR;
	return B_OK;
}


void
AVCodecDecoder::_CountVulkanDecodeResult(bool ok)
{
	if (fCodecContext == NULL || fCodecContext->hw_device_ctx == NULL)
		return;
	if (ok) {
		fVulkanErrors = 0;
		return;
	}
	if (++fVulkanErrors >= kMaxVulkanErrors)
		fVulkanFailed = true;
}

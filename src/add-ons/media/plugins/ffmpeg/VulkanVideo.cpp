/*
 * Copyright 2026, RenkuOS.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "VulkanVideo.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "AVCodecDecoder.h"

extern "C" {
	#include <libavutil/hwcontext.h>
	#include <libavutil/imgutils.h>
	#include <libavutil/macros.h>
	#include <libavutil/version.h>
}

// The device probe needs the Vulkan headers, which FFmpeg's Vulkan
// hwcontext header includes.  Without them, FFmpeg's hwaccel still probes
// the decode queue and the profile when the stream is opened.
#if defined(__has_include)
#	if __has_include(<vulkan/vulkan.h>) \
		&& LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
#		define VULKAN_VIDEO_QUEUE_PROBE 1
extern "C" {
	#include <libavutil/hwcontext_vulkan.h>
}
#	endif
#endif


// On wherever the probe finds a decode queue for the codec and FFmpeg can
// set up a session for the stream's profile; every other stream decodes in
// software.  MEDIA_VULKAN_VIDEO=0 turns it off per process.
static const bool kVulkanVideoDefault = true;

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


/*!	Whether \a device has a queue family that decodes \a codec.  FFmpeg
	checks the stream's profile, level and size against the device when it
	sets up the session, and asks get_format() again when it cannot.
*/
static bool
device_decodes(AVBufferRef* device, AVCodecID codec)
{
#ifdef VULKAN_VIDEO_QUEUE_PROBE
	uint32 operation;
	switch (codec) {
		case AV_CODEC_ID_H264:
			operation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
			break;
		case AV_CODEC_ID_HEVC:
			operation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
			break;
		case AV_CODEC_ID_VP9:
			operation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
			break;
		case AV_CODEC_ID_AV1:
			operation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
			break;
		default:
			return false;
	}

	const AVHWDeviceContext* deviceContext
		= (const AVHWDeviceContext*)device->data;
	const AVVulkanDeviceContext* vulkan
		= (const AVVulkanDeviceContext*)deviceContext->hwctx;
	for (int i = 0; i < vulkan->nb_qf; i++) {
		if ((vulkan->qf[i].flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0
			&& (vulkan->qf[i].video_caps & operation) != 0)
			return true;
	}
	return false;
#else
	(void)device;
	(void)codec;
	return true;
#endif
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


static const int kFrameAlignment = 64;


/*!	Gives \a frame buffers for \a format at \a width x \a height from
	\a pool, which is (re)created for that size when needed.  The frames of
	every decoded picture would otherwise be fresh allocations, and touching
	their new pages costs more than the copies into them.
*/
static int
get_pooled_frame(AVBufferPool** pool, int* poolSize, AVFrame* frame,
	enum AVPixelFormat format, int width, int height)
{
	int size = av_image_get_buffer_size(format, width, height,
		kFrameAlignment);
	if (size < 0)
		return size;
	if (*pool == NULL || *poolSize != size) {
		av_buffer_pool_uninit(pool);
		*pool = av_buffer_pool_init(size + kFrameAlignment, NULL);
		if (*pool == NULL)
			return AVERROR(ENOMEM);
		*poolSize = size;
	}

	frame->buf[0] = av_buffer_pool_get(*pool);
	if (frame->buf[0] == NULL)
		return AVERROR(ENOMEM);
	uint8_t* data = (uint8_t*)FFALIGN((uintptr_t)frame->buf[0]->data,
		(uintptr_t)kFrameAlignment);
	int error = av_image_fill_arrays(frame->data, frame->linesize, data,
		format, width, height, kFrameAlignment);
	if (error < 0)
		return error;
	frame->format = format;
	frame->width = width;
	frame->height = height;
	return 0;
}


/*!	Splits the interleaved chroma plane of an NV12 picture into U and V. */
static void
split_chroma(uint8_t* u, uint8_t* v, const uint8_t* uv, int width)
{
	int x = 0;
#if defined(__SSE2__)
	const __m128i lowBytes = _mm_set1_epi16(0x00ff);
	for (; x + 16 <= width; x += 16) {
		__m128i a = _mm_loadu_si128((const __m128i*)(uv + 2 * x));
		__m128i b = _mm_loadu_si128((const __m128i*)(uv + 2 * x + 16));
		_mm_storeu_si128((__m128i*)(u + x), _mm_packus_epi16(
			_mm_and_si128(a, lowBytes), _mm_and_si128(b, lowBytes)));
		_mm_storeu_si128((__m128i*)(v + x), _mm_packus_epi16(
			_mm_srli_epi16(a, 8), _mm_srli_epi16(b, 8)));
	}
#endif
	for (; x < width; x++) {
		u[x] = uv[2 * x];
		v[x] = uv[2 * x + 1];
	}
}


/*!	Converts an NV12 frame into a YUV420P frame with the same samples and
	properties.  The luma plane is shared with \a src; the chroma planes
	come from \a pool.
*/
static int
nv12_to_yuv420p(AVFrame* dst, const AVFrame* src, AVBufferPool** pool,
	int* poolSize)
{
	const int chromaWidth = (src->width + 1) / 2;
	const int chromaHeight = (src->height + 1) / 2;
	const int chromaLineSize = FFALIGN(chromaWidth, kFrameAlignment);
	const int size = 2 * chromaLineSize * chromaHeight;
	if (*pool == NULL || *poolSize != size) {
		av_buffer_pool_uninit(pool);
		*pool = av_buffer_pool_init(size + kFrameAlignment, NULL);
		if (*pool == NULL)
			return AVERROR(ENOMEM);
		*poolSize = size;
	}

	dst->buf[0] = av_buffer_ref(src->buf[0]);
	dst->buf[1] = av_buffer_pool_get(*pool);
	if (dst->buf[0] == NULL || dst->buf[1] == NULL)
		return AVERROR(ENOMEM);
	int error = av_frame_copy_props(dst, src);
	if (error < 0)
		return error;
	dst->format = AV_PIX_FMT_YUV420P;
	dst->width = src->width;
	dst->height = src->height;
	dst->data[0] = src->data[0];
	dst->linesize[0] = src->linesize[0];
	dst->data[1] = (uint8_t*)FFALIGN((uintptr_t)dst->buf[1]->data,
		(uintptr_t)kFrameAlignment);
	dst->data[2] = dst->data[1] + (size_t)chromaLineSize * chromaHeight;
	dst->linesize[1] = dst->linesize[2] = chromaLineSize;

	for (int y = 0; y < chromaHeight; y++) {
		split_chroma(dst->data[1] + (size_t)y * dst->linesize[1],
			dst->data[2] + (size_t)y * dst->linesize[2],
			src->data[1] + (size_t)y * src->linesize[1], chromaWidth);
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
	if (!device_decodes(fVulkanDevice, fCodec->id)) {
		if (vulkan_video_debug()) {
			fprintf(stderr, "ffmpeg plugin: %s: no Vulkan Video decode "
				"queue\n", avcodec_get_name(fCodec->id));
		}
		release_vulkan_video_device(&fVulkanDevice);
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
	int error = AVERROR(EINVAL);
	if (fRawDecodedPicture->hw_frames_ctx != NULL) {
		const AVHWFramesContext* frames
			= (const AVHWFramesContext*)fRawDecodedPicture->hw_frames_ctx->data;
		error = get_pooled_frame(&fVulkanFramePools[0],
			&fVulkanFramePoolSizes[0], fDownloadedFrame, frames->sw_format,
			fRawDecodedPicture->width, fRawDecodedPicture->height);
	}
	if (error >= 0)
		error = av_hwframe_transfer_data(fDownloadedFrame, fRawDecodedPicture, 0);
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
		error = nv12_to_yuv420p(fRawDecodedPicture, fDownloadedFrame,
			&fVulkanFramePools[1], &fVulkanFramePoolSizes[1]);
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
	fDecodedPixelFormat = AV_PIX_FMT_NONE;
		// taken from the next frame (the size has to stay)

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

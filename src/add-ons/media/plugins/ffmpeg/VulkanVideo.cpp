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

#include <new>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "AVCodecDecoder.h"

extern "C" {
	#include <libavutil/hwcontext.h>
	#include <libavutil/imgutils.h>
	#include <libavutil/log.h>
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

// frames read back at once per stream, and the threads reading them back
static const int32 kReadbackDepth = 4;
static const int32 kReadbackWorkers = 2;

static int32 readback_depth();
static bool readback_fault(int64 frame);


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


#ifdef VULKAN_VIDEO_QUEUE_PROBE


/*!	Whether \a device has a queue family that decodes video at all. */
static bool
device_decodes_video(AVBufferRef* device)
{
	const AVHWDeviceContext* deviceContext
		= (const AVHWDeviceContext*)device->data;
	const AVVulkanDeviceContext* vulkan
		= (const AVVulkanDeviceContext*)deviceContext->hwctx;
	for (int i = 0; i < vulkan->nb_qf; i++) {
		if ((vulkan->qf[i].flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0)
			return true;
	}
	return false;
}


/*!	How many physical devices the instance of \a device has. */
static uint32
physical_device_count(AVBufferRef* device)
{
	const AVHWDeviceContext* deviceContext
		= (const AVHWDeviceContext*)device->data;
	const AVVulkanDeviceContext* vulkan
		= (const AVVulkanDeviceContext*)deviceContext->hwctx;
	if (vulkan->get_proc_addr == NULL)
		return 1;
	PFN_vkEnumeratePhysicalDevices enumerate
		= (PFN_vkEnumeratePhysicalDevices)vulkan->get_proc_addr(vulkan->inst,
			"vkEnumeratePhysicalDevices");
	uint32_t count = 0;
	if (enumerate == NULL || enumerate(vulkan->inst, &count, NULL) < 0)
		return 1;
	return count;
}


#endif	// VULKAN_VIDEO_QUEUE_PROBE


/*!	Creates the Vulkan device for video decoding.  FFmpeg takes the first
	physical device unless told otherwise, and where lavapipe is installed
	that is the software rasteriser, which decodes nothing: look for the
	first device with a video decode queue.
*/
static int
create_vulkan_video_device(AVBufferRef** _device)
{
	int error = av_hwdevice_ctx_create(_device, AV_HWDEVICE_TYPE_VULKAN,
		NULL, NULL, 0);
#ifdef VULKAN_VIDEO_QUEUE_PROBE
	if (error < 0 || device_decodes_video(*_device))
		return error;

	uint32 count = physical_device_count(*_device);
	av_buffer_unref(_device);
	for (uint32 index = 1; index < count; index++) {
		char name[16];
		snprintf(name, sizeof(name), "%" B_PRIu32, index);
		if (av_hwdevice_ctx_create(_device, AV_HWDEVICE_TYPE_VULKAN, name,
				NULL, 0) < 0) {
			*_device = NULL;
			continue;
		}
		if (device_decodes_video(*_device))
			return 0;
		av_buffer_unref(_device);
	}
	return AVERROR(ENODEV);
#else
	return error;
#endif
}


AVBufferRef*
acquire_vulkan_video_device()
{
	pthread_mutex_lock(&sDeviceLock);
	if (sDevice == NULL && !sDeviceFailed) {
		// A machine without a Vulkan device is no error here, the stream
		// decodes in software then: keep FFmpeg from printing "No devices
		// found" and the like to every program's stderr. The level is
		// FFmpeg's own, for all of its users in the team, so only for the
		// length of this call.
		int logLevel = av_log_get_level();
		if (!vulkan_video_debug())
			av_log_set_level(AV_LOG_QUIET);
		int error = create_vulkan_video_device(&sDevice);
		av_log_set_level(logLevel);
		if (error < 0) {
			// no Vulkan, or no device that decodes video: do not try again
			// for every stream of this team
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
	// surfaces for the frames being read back
	fCodecContext->extra_hw_frames = readback_depth() + 1;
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


/*!	Pools and scratch frame of one reader of Vulkan frames.  Each thread
	that reads back has its own: a pool is recreated when the frame size
	changes, which must not race with another thread.
*/
struct VulkanReadbackBuffers {
	AVFrame*		scratch;
	AVBufferPool*	pools[2];
	int				poolSizes[2];

	VulkanReadbackBuffers()
		:
		scratch(NULL)
	{
		for (int i = 0; i < 2; i++) {
			pools[i] = NULL;
			poolSizes[i] = 0;
		}
	}

	~VulkanReadbackBuffers()
	{
		av_frame_free(&scratch);
		for (int i = 0; i < 2; i++)
			av_buffer_pool_uninit(&pools[i]);
	}
};


/*!	Reads the Vulkan frame \a hardware back into system memory and puts the
	result in \a frame (which must be empty): YUV420P for 8-bit 4:2:0 (the
	software decoders' format; NV12 would take a conversion path with other
	rounding), otherwise the transfer format (P010 for 10-bit).  Waits for
	the GPU.
*/
static int
read_back_vulkan_frame(AVFrame* frame, const AVFrame* hardware,
	VulkanReadbackBuffers& buffers, pthread_mutex_t* transferLock = NULL)
{
	if (buffers.scratch == NULL) {
		buffers.scratch = av_frame_alloc();
		if (buffers.scratch == NULL)
			return AVERROR(ENOMEM);
	}
	AVFrame* downloaded = buffers.scratch;
	av_frame_unref(downloaded);

	if (hardware->hw_frames_ctx == NULL)
		return AVERROR(EINVAL);
	const AVHWFramesContext* frames
		= (const AVHWFramesContext*)hardware->hw_frames_ctx->data;
	int error = get_pooled_frame(&buffers.pools[0], &buffers.poolSizes[0],
		downloaded, frames->sw_format, hardware->width, hardware->height);
	if (error >= 0) {
		if (transferLock != NULL)
			pthread_mutex_lock(transferLock);
		error = av_hwframe_transfer_data(downloaded, hardware, 0);
		if (transferLock != NULL)
			pthread_mutex_unlock(transferLock);
	}
	if (error >= 0)
		error = av_frame_copy_props(downloaded, hardware);
	if (error < 0) {
		av_frame_unref(downloaded);
		return error;
	}

	if (downloaded->format == AV_PIX_FMT_NV12) {
		error = nv12_to_yuv420p(frame, downloaded, &buffers.pools[1],
			&buffers.poolSizes[1]);
		av_frame_unref(downloaded);
		if (error < 0)
			av_frame_unref(frame);
		return error;
	}
	av_frame_move_ref(frame, downloaded);
	return 0;
}


// #pragma mark - VulkanReadback


/*!	Reads decoded Vulkan frames back on worker threads, several at a time,
	and hands them out in decoding order.  The decoding thread meanwhile
	feeds the decoder and converts the frames already read back, so GPU
	decoding, the transfers and the colour conversion overlap.
*/
class VulkanReadback {
public:
								VulkanReadback(int32 depth, int32 workers);
								~VulkanReadback();

			status_t			InitCheck() const { return fStatus; }
			int32				Depth() const { return fDepth; }
			int32				Count();

			// takes the reference of hardware, which is left empty
			void				Push(AVFrame* hardware);
			// waits for the oldest frame; B_ERROR when it could not be read
			// back
			status_t			Pop(AVFrame* frame);
			// drops every frame, read back or not
			void				Clear();

private:
	enum {
		kEmpty,
		kQueued,
		kReading,
		kDone
	};

	struct Slot {
		AVFrame*	hardware;
		AVFrame*	frame;
		int32		state;
		int			error;
	};

	static	void*				_WorkerEntry(void* data);
			void				_Worker();

			pthread_mutex_t		fLock;
			pthread_cond_t		fChanged;
			pthread_mutex_t		fTransferLock;
				// FFmpeg reads a frames context back through a pool of
				// transfer command buffers as small as one, which it hands
				// out without a lock: one transfer at a time
			Slot*				fSlots;
			int32				fDepth;
			int32				fHead;
				// oldest frame
			int32				fCount;
			int32				fNextToRead;
			int32				fReading;
			bool				fQuit;
			pthread_t*			fThreads;
			int32				fThreadCount;
			status_t			fStatus;
};


VulkanReadback::VulkanReadback(int32 depth, int32 workers)
	:
	fSlots(NULL),
	fDepth(depth),
	fHead(0),
	fCount(0),
	fNextToRead(0),
	fReading(0),
	fQuit(false),
	fThreads(NULL),
	fThreadCount(0),
	fStatus(B_NO_MEMORY)
{
	pthread_mutex_init(&fLock, NULL);
	pthread_cond_init(&fChanged, NULL);
	pthread_mutex_init(&fTransferLock, NULL);

	fSlots = new(std::nothrow) Slot[depth];
	fThreads = new(std::nothrow) pthread_t[workers];
	if (fSlots == NULL || fThreads == NULL)
		return;
	for (int32 i = 0; i < depth; i++) {
		fSlots[i].hardware = av_frame_alloc();
		fSlots[i].frame = av_frame_alloc();
		fSlots[i].state = kEmpty;
		fSlots[i].error = 0;
		if (fSlots[i].hardware == NULL || fSlots[i].frame == NULL)
			return;
	}
	for (int32 i = 0; i < workers; i++) {
		if (pthread_create(&fThreads[i], NULL, _WorkerEntry, this) != 0)
			break;
		fThreadCount++;
	}
	if (fThreadCount > 0)
		fStatus = B_OK;
}


VulkanReadback::~VulkanReadback()
{
	pthread_mutex_lock(&fLock);
	fQuit = true;
	pthread_cond_broadcast(&fChanged);
	pthread_mutex_unlock(&fLock);
	for (int32 i = 0; i < fThreadCount; i++)
		pthread_join(fThreads[i], NULL);

	if (fSlots != NULL) {
		for (int32 i = 0; i < fDepth; i++) {
			av_frame_free(&fSlots[i].hardware);
			av_frame_free(&fSlots[i].frame);
		}
	}
	delete[] fSlots;
	delete[] fThreads;
	pthread_mutex_destroy(&fTransferLock);
	pthread_cond_destroy(&fChanged);
	pthread_mutex_destroy(&fLock);
}


int32
VulkanReadback::Count()
{
	pthread_mutex_lock(&fLock);
	int32 count = fCount;
	pthread_mutex_unlock(&fLock);
	return count;
}


void
VulkanReadback::Push(AVFrame* hardware)
{
	pthread_mutex_lock(&fLock);
	while (fCount == fDepth)
		pthread_cond_wait(&fChanged, &fLock);
	Slot& slot = fSlots[(fHead + fCount) % fDepth];
	av_frame_move_ref(slot.hardware, hardware);
	slot.state = kQueued;
	slot.error = 0;
	fCount++;
	pthread_cond_broadcast(&fChanged);
	pthread_mutex_unlock(&fLock);
}


status_t
VulkanReadback::Pop(AVFrame* frame)
{
	pthread_mutex_lock(&fLock);
	if (fCount == 0) {
		pthread_mutex_unlock(&fLock);
		return B_BAD_VALUE;
	}
	Slot& slot = fSlots[fHead];
	while (slot.state != kDone)
		pthread_cond_wait(&fChanged, &fLock);

	status_t status = slot.error < 0 ? B_ERROR : B_OK;
	av_frame_unref(frame);
	if (status == B_OK)
		av_frame_move_ref(frame, slot.frame);
	av_frame_unref(slot.frame);
	slot.state = kEmpty;
	fHead = (fHead + 1) % fDepth;
	fCount--;
	fNextToRead--;
	pthread_cond_broadcast(&fChanged);
	pthread_mutex_unlock(&fLock);
	return status;
}


void
VulkanReadback::Clear()
{
	pthread_mutex_lock(&fLock);
	// let the reads in progress finish: their frames reference the decoder
	while (fReading > 0)
		pthread_cond_wait(&fChanged, &fLock);
	for (int32 i = 0; i < fDepth; i++) {
		av_frame_unref(fSlots[i].hardware);
		av_frame_unref(fSlots[i].frame);
		fSlots[i].state = kEmpty;
	}
	fHead = 0;
	fCount = 0;
	fNextToRead = 0;
	pthread_cond_broadcast(&fChanged);
	pthread_mutex_unlock(&fLock);
}


/*static*/ void*
VulkanReadback::_WorkerEntry(void* data)
{
	((VulkanReadback*)data)->_Worker();
	return NULL;
}


/*!	Reads the queued frames back, the oldest first. */
void
VulkanReadback::_Worker()
{
	VulkanReadbackBuffers buffers;

	pthread_mutex_lock(&fLock);
	while (true) {
		// fNextToRead counts from fHead: the oldest frame nobody reads yet
		while (!fQuit && fNextToRead >= fCount)
			pthread_cond_wait(&fChanged, &fLock);
		if (fQuit)
			break;

		Slot& slot = fSlots[(fHead + fNextToRead) % fDepth];
		fNextToRead++;
		fReading++;
		slot.state = kReading;
		pthread_mutex_unlock(&fLock);

		int error = read_back_vulkan_frame(slot.frame, slot.hardware, buffers,
			&fTransferLock);

		pthread_mutex_lock(&fLock);
		av_frame_unref(slot.hardware);
		slot.error = error;
		slot.state = kDone;
		fReading--;
		pthread_cond_broadcast(&fChanged);
	}
	pthread_mutex_unlock(&fLock);
}


// #pragma mark - AVCodecDecoder read-back


/*!	Reads a Vulkan frame in fRawDecodedPicture back into system memory
	(see read_back_vulkan_frame()) and puts it in its place.
*/
status_t
AVCodecDecoder::_DownloadVulkanFrame()
{
	if (fRawDecodedPicture->format != AV_PIX_FMT_VULKAN)
		return B_OK;

	if (fReadbackBuffers == NULL) {
		fReadbackBuffers = new(std::nothrow) VulkanReadbackBuffers;
		if (fReadbackBuffers == NULL)
			return B_NO_MEMORY;
	}
	if (fDownloadedFrame == NULL) {
		fDownloadedFrame = av_frame_alloc();
		if (fDownloadedFrame == NULL)
			return B_NO_MEMORY;
	}

	av_frame_unref(fDownloadedFrame);
	int error = read_back_vulkan_frame(fDownloadedFrame, fRawDecodedPicture,
		*fReadbackBuffers);
	av_frame_unref(fRawDecodedPicture);
	if (error >= 0 && readback_fault(++fVulkanFramesRead)) {
		av_frame_unref(fDownloadedFrame);
		error = AVERROR(EIO);
	}
	if (error < 0) {
		fVulkanFailed = true;
		return B_ERROR;
	}
	av_frame_move_ref(fRawDecodedPicture, fDownloadedFrame);
	return B_OK;
}


/*!	How many frames a stream reads back at once (0: one at a time, on the
	decoding thread); MEDIA_VULKAN_VIDEO_DEPTH overrides it.
*/
static int32
readback_depth()
{
	const char* value = getenv("MEDIA_VULKAN_VIDEO_DEPTH");
	if (value != NULL && value[0] != '\0') {
		int32 depth = atoi(value);
		return depth < 0 ? 0 : (depth > 16 ? 16 : depth);
	}
	return kReadbackDepth;
}


/*!	Whether reading back the \a frame'th frame of a stream (from 1) is to
	fail, for tests of the fallback to software in the middle of a stream:
	MEDIA_VULKAN_VIDEO_FAIL_AT names the frame.
*/
static bool
readback_fault(int64 frame)
{
	const char* value = getenv("MEDIA_VULKAN_VIDEO_FAIL_AT");
	return value != NULL && value[0] != '\0' && atoll(value) == frame;
}


/*!	Decodes the next video frame into fRawDecodedPicture with up to
	readback_depth() frames being read back meanwhile.  Returns like
	_DecodeNextVideoFrame().
*/
status_t
AVCodecDecoder::_DecodeNextVulkanVideoFrame()
{
	if (fVulkanReadback == NULL) {
		int32 depth = readback_depth();
		fVulkanReadback = new(std::nothrow) VulkanReadback(depth,
			kReadbackWorkers);
		if (fVulkanReadback == NULL)
			return B_NO_MEMORY;
		if (fVulkanReadback->InitCheck() != B_OK) {
			delete fVulkanReadback;
			fVulkanReadback = NULL;
			return B_NO_MEMORY;
		}
	}

	while (!fVulkanEndOfStream
		&& fVulkanReadback->Count() < fVulkanReadback->Depth()) {
		status_t status = _ReceiveVideoFrame();
		if (status == B_LAST_BUFFER_ERROR) {
			fVulkanEndOfStream = true;
			break;
		}
		if (status != B_OK) {
			if (fVulkanReadback->Count() > 0)
				break;
			return status;
		}
		if (fRawDecodedPicture->format != AV_PIX_FMT_VULKAN) {
			// the stream went to software (the read-back queue was
			// cleared): take this frame as it is
			return _HandleNewVideoFrameAndUpdateSystemState();
		}
		fVulkanReadback->Push(fRawDecodedPicture);
	}

	if (fVulkanReadback->Count() == 0)
		return B_LAST_BUFFER_ERROR;

	status_t popStatus = fVulkanReadback->Pop(fRawDecodedPicture);
	if (popStatus == B_OK && readback_fault(++fVulkanFramesRead)) {
		av_frame_unref(fRawDecodedPicture);
		popStatus = B_ERROR;
	}
	if (popStatus != B_OK) {
		fVulkanFailed = true;
		if (_FallBackToSoftwareDecoding("Vulkan frame download failed")
				!= B_OK)
			return B_ERROR;
		return _DecodeNextVideoFrame();
	}
	return _HandleNewVideoFrameAndUpdateSystemState();
}


/*!	Whether the next frame should come through _DecodeNextVulkanVideoFrame().
*/
bool
AVCodecDecoder::_UseVulkanReadback()
{
	return fVulkanChosen && !fVulkanFailed && fCodecContext != NULL
		&& fCodecContext->hw_device_ctx != NULL && readback_depth() > 0;
}


/*!	Drops the frames being read back, after a seek or a fallback. */
void
AVCodecDecoder::_ClearVulkanReadback()
{
	if (fVulkanReadback != NULL)
		fVulkanReadback->Clear();
	fVulkanEndOfStream = false;
}


/*!	Frees the read-back threads and buffers. */
void
AVCodecDecoder::_FreeVulkanReadback()
{
	delete fVulkanReadback;
	fVulkanReadback = NULL;
	delete fReadbackBuffers;
	fReadbackBuffers = NULL;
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
	// frames in flight reference the hardware context
	_ClearVulkanReadback();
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

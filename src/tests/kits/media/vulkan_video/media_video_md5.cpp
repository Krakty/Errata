/*
 * Copyright 2026, RenkuOS.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Decodes the first video track of a file through the Media Kit
	(BMediaFile/BMediaTrack, so through the installed decoder plugins) into
	B_RGB32 or B_YCbCr422 and prints one MD5 per frame, or with --bench the
	frame rate and CPU time of the decoding.

	Run it once with MEDIA_VULKAN_VIDEO=0 and once with MEDIA_VULKAN_VIDEO=1
	to compare the software and the Vulkan Video paths of the ffmpeg plugin
	(run_media_conformance.sh does that).

	--repeat N decodes the file N times in the same process (--bench
	implied) and prints the team's memory after each pass, for soak tests.

	--seek F1,F2,... decodes --frames N frames (default 8) from the start,
	then seeks to the key frame at or before each frame number in turn and
	decodes N frames from there.  The lines carry the frame's index in the
	stream, so they can be compared with those of a plain run
	(run_media_seek.sh does that).

	--dump FILE writes the visible pixels of the first frame to FILE as they
	come (B_RGB32: blue, green, red, alpha), to compare the colour conversion
	with a reference (make_range_clips.sh).

	Usage: media_video_md5 [--bench] [--frames N] [--repeat N] [--yuv]
		[--seek F1,F2,...] [--dump FILE] <file>
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

#include <MediaFile.h>
#include <MediaTrack.h>
#include <OS.h>


// #pragma mark - MD5 (RFC 1321)


struct md5_context {
	uint32	state[4];
	uint64	length;
	uint8	buffer[64];
};


static const uint32 kMD5Sines[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
	0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
	0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
	0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
	0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
	0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
	0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
	0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
	0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
};

static const uint8 kMD5Shifts[64] = {
	7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
	5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
	6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};


static void
md5_block(md5_context* context, const uint8* block)
{
	uint32 words[16];
	for (int i = 0; i < 16; i++) {
		words[i] = block[i * 4] | (block[i * 4 + 1] << 8)
			| (block[i * 4 + 2] << 16) | ((uint32)block[i * 4 + 3] << 24);
	}

	uint32 a = context->state[0];
	uint32 b = context->state[1];
	uint32 c = context->state[2];
	uint32 d = context->state[3];
	for (int i = 0; i < 64; i++) {
		uint32 f;
		int g;
		if (i < 16) {
			f = (b & c) | (~b & d);
			g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c);
			g = (5 * i + 1) % 16;
		} else if (i < 48) {
			f = b ^ c ^ d;
			g = (3 * i + 5) % 16;
		} else {
			f = c ^ (b | ~d);
			g = (7 * i) % 16;
		}
		uint32 next = d;
		d = c;
		c = b;
		uint32 sum = a + f + kMD5Sines[i] + words[g];
		b = b + ((sum << kMD5Shifts[i]) | (sum >> (32 - kMD5Shifts[i])));
		a = next;
	}
	context->state[0] += a;
	context->state[1] += b;
	context->state[2] += c;
	context->state[3] += d;
}


static void
md5_init(md5_context* context)
{
	context->state[0] = 0x67452301;
	context->state[1] = 0xefcdab89;
	context->state[2] = 0x98badcfe;
	context->state[3] = 0x10325476;
	context->length = 0;
}


static void
md5_update(md5_context* context, const uint8* data, size_t size)
{
	size_t used = context->length % 64;
	context->length += size;
	if (used > 0) {
		size_t fill = 64 - used;
		if (size < fill) {
			memcpy(context->buffer + used, data, size);
			return;
		}
		memcpy(context->buffer + used, data, fill);
		md5_block(context, context->buffer);
		data += fill;
		size -= fill;
	}
	for (; size >= 64; data += 64, size -= 64)
		md5_block(context, data);
	memcpy(context->buffer, data, size);
}


static void
md5_final(md5_context* context, char hex[33])
{
	uint64 bits = context->length * 8;
	uint8 pad[72] = { 0x80 };
	size_t used = context->length % 64;
	size_t padSize = used < 56 ? 56 - used : 120 - used;
	md5_update(context, pad, padSize);
	uint8 lengthBytes[8];
	for (int i = 0; i < 8; i++)
		lengthBytes[i] = bits >> (8 * i);
	md5_update(context, lengthBytes, 8);
	for (int i = 0; i < 16; i++) {
		sprintf(hex + i * 2, "%02x",
			(context->state[i / 4] >> (8 * (i % 4))) & 0xff);
	}
}


// #pragma mark -


static bigtime_t
cpu_time()
{
	struct rusage usage;
	getrusage(RUSAGE_SELF, &usage);
	return (bigtime_t)usage.ru_utime.tv_sec * 1000000 + usage.ru_utime.tv_usec
		+ (bigtime_t)usage.ru_stime.tv_sec * 1000000 + usage.ru_stime.tv_usec;
}


static size_t
team_memory()
{
	size_t total = 0;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		total += info.ram_size;
	return total;
}


static const char* sDumpPath = NULL;


static int decode_file(const char* path, bool bench, bool yuv,
	int64 maxFrames, const char* seeks);


int
main(int argc, char** argv)
{
	bool bench = false;
	bool yuv = false;
	int64 maxFrames = -1;
	int64 repeat = 0;
	const char* path = NULL;
	const char* seeks = NULL;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--bench") == 0)
			bench = true;
		else if (strcmp(argv[i], "--yuv") == 0)
			yuv = true;
		else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
			maxFrames = atoll(argv[++i]);
		else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc)
			repeat = atoll(argv[++i]);
		else if (strcmp(argv[i], "--seek") == 0 && i + 1 < argc)
			seeks = argv[++i];
		else if (strcmp(argv[i], "--dump") == 0 && i + 1 < argc)
			sDumpPath = argv[++i];
		else
			path = argv[i];
	}
	if (path == NULL) {
		fprintf(stderr, "usage: %s [--bench] [--frames N] [--repeat N] [--yuv] "
			"[--seek F1,F2,...] [--dump FILE] <file>\n", argv[0]);
		return 2;
	}

	if (repeat <= 0)
		return decode_file(path, bench, yuv, maxFrames, seeks);

	for (int64 pass = 0; pass < repeat; pass++) {
		int result = decode_file(path, true, yuv, maxFrames, seeks);
		printf("pass=%" B_PRId64 " time=%" B_PRIdBIGTIME " team_memory=%zu "
			"result=%d\n", pass, system_time(), team_memory(), result);
		fflush(stdout);
		if (result != 0)
			return result;
	}
	return 0;
}


static int
decode_file(const char* path, bool bench, bool yuv, int64 maxFrames,
	const char* seeks)
{

	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK) {
		fprintf(stderr, "%s: not found\n", path);
		return 2;
	}
	BMediaFile file(&ref);
	if (file.InitCheck() != B_OK) {
		fprintf(stderr, "%s: %s\n", path, strerror(file.InitCheck()));
		return 2;
	}

	BMediaTrack* track = NULL;
	media_format format;
	for (int32 i = 0; i < file.CountTracks(); i++) {
		BMediaTrack* candidate = file.TrackAt(i);
		if (candidate == NULL)
			continue;
		media_format encoded;
		if (candidate->EncodedFormat(&encoded) == B_OK
			&& encoded.type == B_MEDIA_ENCODED_VIDEO) {
			track = candidate;
			break;
		}
		file.ReleaseTrack(candidate);
	}
	if (track == NULL) {
		fprintf(stderr, "%s: no video track\n", path);
		return 2;
	}

	format = media_format();
	format.type = B_MEDIA_RAW_VIDEO;
	format.u.raw_video.display.format = yuv ? B_YCbCr422 : B_RGB32;
	status_t status = track->DecodedFormat(&format);
	if (status != B_OK) {
		fprintf(stderr, "%s: DecodedFormat: %s\n", path, strerror(status));
		return 2;
	}

	uint32 width = format.u.raw_video.display.line_width;
	uint32 height = format.u.raw_video.display.line_count;
	uint32 bytesPerRow = format.u.raw_video.display.bytes_per_row;
	size_t frameSize = (size_t)bytesPerRow * height;
	uint8* buffer = (uint8*)malloc(frameSize);
	if (buffer == NULL)
		return 2;

	bigtime_t startReal = system_time();
	bigtime_t startCPU = cpu_time();
	int64 frames = 0;
	int64 index = 0;
		// of the next frame in the stream
	int64 inRun = 0;
		// frames decoded since the start or the last seek
	if (seeks != NULL && maxFrames < 0)
		maxFrames = 8;
	while (true) {
		if (maxFrames >= 0 && inRun >= maxFrames) {
			if (seeks == NULL || *seeks == '\0')
				break;
			// the next seek target
			char* end;
			int64 target = strtoll(seeks, &end, 10);
			seeks = *end == ',' ? end + 1 : end;
			int64 landed = target;
			status = track->SeekToFrame(&landed,
				B_MEDIA_SEEK_CLOSEST_BACKWARD);
			if (status != B_OK) {
				fprintf(stderr, "%s: seek to frame %" B_PRId64 ": %s\n", path,
					target, strerror(status));
				free(buffer);
				file.ReleaseTrack(track);
				return 1;
			}
			fprintf(stderr, "seek %" B_PRId64 " landed %" B_PRId64 "\n",
				target, landed);
			index = landed;
			inRun = 0;
		}

		int64 count = 1;
		media_header header;
		status = track->ReadFrames(buffer, &count, &header);
		if (status != B_OK || count < 1) {
			if (seeks == NULL || *seeks == '\0')
				break;
			// the end of the stream: go on with the next seek
			inRun = maxFrames;
			continue;
		}
		if (sDumpPath != NULL && frames == 0) {
			FILE* dump = fopen(sDumpPath, "wb");
			if (dump == NULL) {
				fprintf(stderr, "%s: %s\n", sDumpPath, strerror(errno));
			} else {
				uint32 rowBytes = yuv ? width * 2 : width * 4;
				for (uint32 y = 0; y < height; y++)
					fwrite(buffer + (size_t)y * bytesPerRow, 1, rowBytes, dump);
				fclose(dump);
			}
		}
		if (!bench) {
			md5_context context;
			md5_init(&context);
			// only the visible pixels
			uint32 rowBytes = yuv ? width * 2 : width * 4;
			for (uint32 y = 0; y < height; y++)
				md5_update(&context, buffer + (size_t)y * bytesPerRow, rowBytes);
			char hex[33];
			md5_final(&context, hex);
			printf("%" B_PRId64 " %" B_PRId64 " %s\n", index,
				header.start_time, hex);
		}
		frames++;
		index++;
		inRun++;
	}
	bigtime_t real = system_time() - startReal;
	bigtime_t cpu = cpu_time() - startCPU;

	fprintf(bench ? stdout : stderr,
		"frames=%" B_PRId64 " size=%" B_PRIu32 "x%" B_PRIu32
		" seconds=%.3f fps=%.1f cpu_seconds=%.3f cpu_percent=%.0f\n",
		frames, width, height, real / 1e6,
		real > 0 ? frames * 1e6 / real : 0.0, cpu / 1e6,
		real > 0 ? 100.0 * cpu / real : 0.0);

	free(buffer);
	file.ReleaseTrack(track);
	return frames > 0 ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Decodes every track of the given media files to the end.

	Run it under the guarded heap to catch decoders that read past their
	input, for example:
	LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=g decode_all_test clip.mp4

	The FFmpeg decoders read up to AV_INPUT_BUFFER_PADDING_SIZE bytes past
	the end of the codec extradata; AVCodecDecoder used to hand them an
	unpadded copy (an MPEG-4 video with "Lavc" user data in its header
	faulted in decode_user_data()).
*/


#include <MediaFile.h>
#include <MediaTrack.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static int
decode_file(const char* path)
{
	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK) {
		printf("FAIL: %s not found\n", path);
		return 1;
	}

	BMediaFile file(&ref);
	if (file.InitCheck() != B_OK) {
		printf("FAIL: %s: %s\n", path, strerror(file.InitCheck()));
		return 1;
	}

	int failures = 0;
	for (int32 i = 0; i < file.CountTracks(); i++) {
		BMediaTrack* track = file.TrackAt(i);
		media_format format;
		memset(&format, 0, sizeof(format));
		track->EncodedFormat(&format);
		bool video = format.IsVideo();
		memset(&format, 0, sizeof(format));
		if (video) {
			format.type = B_MEDIA_RAW_VIDEO;
			format.u.raw_video.display.format = B_RGB32;
		} else
			format.type = B_MEDIA_RAW_AUDIO;
		status_t status = track->DecodedFormat(&format);
		if (status != B_OK) {
			printf("FAIL: %s track %" B_PRId32 ": DecodedFormat: %s\n", path,
				i, strerror(status));
			failures++;
			file.ReleaseTrack(track);
			continue;
		}

		size_t bufferSize = video
			? format.u.raw_video.display.line_width
				* format.u.raw_video.display.line_count * 4
			: format.u.raw_audio.buffer_size;
		if (bufferSize == 0)
			bufferSize = 1024 * 1024;
		char* buffer = (char*)malloc(bufferSize + 65536);

		int64 frames = 0;
		int64 chunks = 0;
		while (true) {
			int64 count = 0;
			media_header header;
			status = track->ReadFrames(buffer, &count, &header);
			if (status != B_OK)
				break;
			frames += count;
			chunks++;
		}
		free(buffer);
		printf("%s track %" B_PRId32 " (%s): %" B_PRId64 " frames in %"
			B_PRId64 " reads, ended with %s\n", path, i,
			video ? "video" : "audio", frames, chunks, strerror(status));
		if (frames == 0)
			failures++;
		file.ReleaseTrack(track);
	}
	return failures;
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <media file> ...\n", argv[0]);
		return 2;
	}

	int failures = 0;
	for (int i = 1; i < argc; i++)
		failures += decode_file(argv[i]);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

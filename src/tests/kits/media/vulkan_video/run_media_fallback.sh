#!/bin/sh
# Copyright 2026, Errata.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Makes the ffmpeg plugin's Vulkan Video path fail in the middle of each
# file (MEDIA_VULKAN_VIDEO_FAIL_AT: reading back that frame fails) and
# checks the fallback to software for the rest of the stream:
#  - the frames before the failure are those of a software decode;
#  - the stream is decoded to its end, and not stopped by the software
#    frames' other pixel format (P010 from Vulkan, YUV420P10 from the
#    software decoders of 10-bit streams);
#  - from the next key frame on the frames are again those of a software
#    decode, compared by time stamp.  The software decoder starts in the
#    middle of a group of pictures, so the frames up to that key frame are
#    missing or damaged: at most RECOVER frames (default 64) may be.
# The files need a key frame at least every RECOVER - 8 frames.
#
# FAIL_AT is the frame that fails (default 40, from 1).
#
# Usage: run_media_fallback.sh <media_video_md5> <out dir> <file>...

set -u

tool=$1
out=$2
shift 2
mkdir -p "$out"

failAt=${FAIL_AT:-40}
recover=${RECOVER:-64}

fail=0
for file in "$@"; do
	name=$(basename "$file")
	MEDIA_VULKAN_VIDEO=0 "$tool" "$file" >"$out/$name.sw.md5" \
		2>"$out/$name.sw.log"
	sw_rc=$?
	MEDIA_VULKAN_VIDEO=1 MEDIA_VULKAN_VIDEO_DEBUG=1 \
		MEDIA_VULKAN_VIDEO_FAIL_AT=$failAt "$tool" "$file" \
		>"$out/$name.fb.md5" 2>"$out/$name.fb.log"
	fb_rc=$?

	frames=$(wc -l <"$out/$name.sw.md5" | tr -d ' ')
	fb_frames=$(wc -l <"$out/$name.fb.md5" | tr -d ' ')
	vulkan=no
	grep -q ': Vulkan Video$' "$out/$name.fb.log" && vulkan=yes
	fellBack=no
	grep -q 'software decoding (Vulkan frame download failed)' \
		"$out/$name.fb.log" && fellBack=yes
	stopped=no
	grep -q 'changed mid-stream' "$out/$name.fb.log" && stopped=yes

	# head: leading lines identical to the software run; tail: the software
	# index of the first frame after the last one that is missing from or
	# differs from the software run; end: whether the last frame is the
	# stream's last
	result=$(awk 'NR == FNR { index_of[$2] = $1; md5[$2] = $3; last = $2; next }
		{
			if (!broken && $1 == index_of[$2] && $3 == md5[$2]) {
				head++
				tail = head
			} else {
				broken = 1
				if (!(($2 in md5) && $3 == md5[$2]))
					tail = -1
				else if (tail < 0 || !started) {
					tail = index_of[$2]
					started = 1
				}
			}
			final = $2
		}
		END { print head + 0, tail + 0, final == last ? "yes" : "no" }' \
		"$out/$name.sw.md5" "$out/$name.fb.md5")
	set -- $result
	head=$1
	tail=$2
	end=$3

	status=PASS
	if [ $sw_rc -ne 0 ] || [ $fb_rc -ne 0 ] || [ "$frames" -eq 0 ] ||
		[ $vulkan != yes ] || [ $fellBack != yes ] || [ $stopped != no ] ||
		[ "$head" -ne $((failAt - 1)) ] || [ "$end" != yes ] ||
		[ "$tail" -lt 0 ] || [ "$tail" -gt $((failAt + recover)) ]; then
		status=FAIL
	fi
	[ "$status" = PASS ] || fail=1
	echo "$status $name frames=$frames fallback_frames=$fb_frames" \
		"vulkan=$vulkan fell_back=$fellBack stopped=$stopped" \
		"same_before=$head same_again_from=$tail to_end=$end"
done
exit $fail

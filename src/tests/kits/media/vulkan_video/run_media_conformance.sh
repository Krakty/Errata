#!/bin/sh
# Copyright 2026, RenkuOS.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Decodes each file through the Media Kit twice, with the ffmpeg plugin's
# software path (MEDIA_VULKAN_VIDEO=0) and its Vulkan Video path
# (MEDIA_VULKAN_VIDEO=1), and compares the per-frame MD5s of the B_RGB32
# output.  The Vulkan run must report that it used Vulkan Video, unless
# EXPECT_SOFTWARE=1 (fallback tests).
# REPEAT=N (default 1) decodes each file N times per path; every run must
# give the same frames (an output pixel the converter leaves unwritten shows
# up as a difference between runs, see the plugin's padded-rows buffer).
#
# Usage: run_media_conformance.sh <media_video_md5> <out dir> <file>...

set -u

tool=$1
out=$2
shift 2
mkdir -p "$out"

fail=0
for file in "$@"; do
	name=$(basename "$file")
	MEDIA_VULKAN_VIDEO=0 "$tool" "$file" >"$out/$name.sw.md5" \
		2>"$out/$name.sw.log"
	sw_rc=$?
	MEDIA_VULKAN_VIDEO=1 MEDIA_VULKAN_VIDEO_DEBUG=1 "$tool" "$file" \
		>"$out/$name.hw.md5" 2>"$out/$name.hw.log"
	hw_rc=$?

	# further runs of both paths must give the same frames as the first
	unstable=0
	run=2
	while [ $run -le "${REPEAT:-1}" ]; do
		MEDIA_VULKAN_VIDEO=0 "$tool" "$file" >"$out/$name.sw.$run.md5" \
			2>/dev/null || sw_rc=1
		MEDIA_VULKAN_VIDEO=1 "$tool" "$file" >"$out/$name.hw.$run.md5" \
			2>/dev/null || hw_rc=1
		cmp -s "$out/$name.sw.md5" "$out/$name.sw.$run.md5" ||
			unstable=$((unstable + 1))
		cmp -s "$out/$name.hw.md5" "$out/$name.hw.$run.md5" ||
			unstable=$((unstable + 1))
		run=$((run + 1))
	done

	frames=$(wc -l <"$out/$name.sw.md5" | tr -d ' ')
	hw_frames=$(wc -l <"$out/$name.hw.md5" | tr -d ' ')
	match=$(paste -d ' ' "$out/$name.sw.md5" "$out/$name.hw.md5" |
		awk '$3 == $6 && $3 != "" { n++ } END { print n + 0 }')
	# "<codec> <w>x<h>: Vulkan Video" when a session was set up; the
	# probe's "no Vulkan Video decode queue" means software
	if grep -q ': Vulkan Video$' "$out/$name.hw.log"; then
		path=vulkan
	else
		path=software
	fi
	if grep -q 'software decoding' "$out/$name.hw.log"; then
		path="$path+fallback"
	fi

	status=PASS
	if [ $sw_rc -ne 0 ] || [ $hw_rc -ne 0 ] || [ "$frames" -eq 0 ] ||
		[ "$match" -ne "$frames" ] || [ "$hw_frames" -ne "$frames" ] ||
		[ $unstable -ne 0 ]; then
		status=FAIL
	elif [ "${EXPECT_SOFTWARE:-0}" = 1 ]; then
		case $path in vulkan) status=FAIL ;; esac
	elif [ "$path" != vulkan ]; then
		status=FAIL
	fi
	[ "$status" = PASS ] || fail=1
	echo "$status $name frames=$frames hw_frames=$hw_frames match=$match" \
		"path=$path unstable=$unstable/$(( 2 * (${REPEAT:-1} - 1) ))"
done
exit $fail

#!/bin/sh
# Copyright 2026, Errata.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Seeks around in each file through the Media Kit and checks that every
# frame decoded after a seek is the frame a plain decode from the start
# gives for the same position (per-frame MD5 of the B_RGB32 output).  With
# the ffmpeg plugin's Vulkan Video path this also covers dropping the frames
# still being read back when the seek arrives.
#
# SEEKS is the list of frame numbers to seek to (default: forwards,
# backwards, the first frame, and beyond what was decoded); FRAMES the
# frames decoded after each (default 8).  The environment selects the
# path (MEDIA_VULKAN_VIDEO=0 or 1).  A file needs several key frames: one
# where every seek lands on the same frame fails.
#
# Usage: run_media_seek.sh <media_video_md5> <out dir> <file>...

set -u

tool=$1
out=$2
shift 2
mkdir -p "$out"

seeks=${SEEKS:-45,10,0,90,31,60}
frames=${FRAMES:-8}

fail=0
for file in "$@"; do
	name=$(basename "$file")
	"$tool" "$file" >"$out/$name.linear.md5" 2>"$out/$name.linear.log"
	linear_rc=$?
	"$tool" --frames "$frames" --seek "$seeks" "$file" \
		>"$out/$name.seek.md5" 2>"$out/$name.seek.log"
	seek_rc=$?

	total=$(wc -l <"$out/$name.linear.md5" | tr -d ' ')
	landed=$(grep -c '^seek ' "$out/$name.seek.log")
	places=$(grep '^seek ' "$out/$name.seek.log" | awk '{ print $4 }' |
		sort -u | wc -l | tr -d ' ')
	# every line of the seek run must be a line of the linear run:
	# same index, same time stamp, same pixels
	result=$(awk 'NR == FNR { line[$1] = $0; next }
		{ n++; if (line[$1] != $0) bad++ }
		END { print n + 0, bad + 0 }' "$out/$name.linear.md5" \
		"$out/$name.seek.md5")
	checked=${result% *}
	bad=${result#* }

	status=PASS
	if [ $linear_rc -ne 0 ] || [ $seek_rc -ne 0 ] || [ "$total" -eq 0 ] ||
		[ "$places" -lt 2 ] || [ "$checked" -le "$frames" ] ||
		[ "$bad" -ne 0 ]; then
		status=FAIL
	fi
	[ "$status" = PASS ] || fail=1
	echo "$status $name frames=$total seeks=$landed key_frames_hit=$places" \
		"checked=$checked mismatched=$bad"
done
exit $fail

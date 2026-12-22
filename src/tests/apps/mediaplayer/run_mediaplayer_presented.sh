#!/bin/sh
# Copyright 2026, RenkuOS.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Plays a clip in MediaPlayer in real time and checks how many frames the
# video view really showed, from MediaPlayer's frame statistics
# (MEDIAPLAYER_FRAME_STATS, printed by its VideoConsumer).  PASS when the
# frames presented per second, counted from the first frame shown until
# MediaPlayer quits, reach <min percent> of the clip's frame rate.
#
# The producer used to give up on a frame it was more than five frames late
# for without decoding anything, so it never caught up and showed about one
# frame per group of pictures; it printed no drop for those.  This test sees
# that.
#
# MediaPlayer must not be running already; the clip must be longer than
# <seconds> + 2.  MEDIAPLAYER selects the binary.
#
# Usage: run_mediaplayer_presented.sh <clip> <clip fps> <seconds>
#	<min percent> [<log>]

set -u

clip=$1
fps=$2
seconds=$3
minPercent=$4
log=${5:-/tmp/run_mediaplayer_presented.log}
player=${MEDIAPLAYER:-/boot/system/apps/MediaPlayer}

# start at the beginning: MediaPlayer resumes a file at the frame it
# stored in the file's Media:Frame attribute when it last played it
rmattr Media:Frame "$clip" 2>/dev/null

MEDIAPLAYER_FRAME_STATS=1 "$player" "$clip" >"$log" 2>&1 &
pid=$!
sleep "$seconds"
# a clean quit prints the final statistics
hey "$pid" quit >/dev/null 2>&1 || hey MediaPlayer quit >/dev/null 2>&1
for i in 1 2 3 4 5 6 7 8 9 10; do
	kill -0 $pid 2>/dev/null || break
	sleep 1
done
kill $pid 2>/dev/null
wait $pid 2>/dev/null

# "VideoConsumer: frame stats (final): <s> s: delivered <n> presented <n>
# late <n> | ..."; without a final line the last periodic one
line=$(grep 'VideoConsumer: frame stats (final)' "$log" | tail -1)
[ -n "$line" ] || line=$(grep 'VideoConsumer: frame stats' "$log" | tail -1)
producerDropped=$(grep -c 'VideoProducer: dropped frame' "$log")

if [ -z "$line" ]; then
	echo "FAIL $(basename "$clip"): no frame statistics (no frame shown?)"
	exit 1
fi

echo "$line" | awk -v fps="$fps" -v min="$minPercent" \
	-v name="$(basename "$clip")" -v dropped="$producerDropped" '
{
	for (i = 1; i <= NF; i++) {
		if ($i == "s:" && seconds == "")
			seconds = $(i - 1)
		if ($i == "delivered" && delivered == "")
			delivered = $(i + 1)
		if ($i == "presented" && presented == "")
			presented = $(i + 1)
		if ($i == "late" && late == "")
			late = $(i + 1)
	}
	rate = seconds > 0 ? presented / seconds : 0
	percent = 100 * rate / fps
	status = percent >= min ? "PASS" : "FAIL"
	printf "%s %s: %.1f s, presented %d (%.1f fps, %.0f%% of %s), "\
		"delivered %d, late %d, producer dropped %d\n", status, name,
		seconds, presented, rate, percent, fps, delivered, late, dropped
	exit status == "PASS" ? 0 : 1
}'

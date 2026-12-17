#!/bin/sh
# Copyright 2026, RenkuOS.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Compares the ffmpeg plugin's software and Vulkan Video paths per clip:
#  - decode throughput through the Media Kit (media_video_md5 --bench,
#    three runs; frame rate and process CPU),
#  - real-time playback in MediaPlayer: frames its VideoProducer dropped
#    (it prints one line per dropped frame) and the guest CPU used while
#    playing (from the idle threads' kernel time).
# MediaPlayer must not be running already; the clips must not be longer than
# <seconds>.  MODES="0 1" (the default) selects the paths: 0 software,
# 1 Vulkan Video.
#
# Usage: run_media_bench.sh <media_video_md5> <out dir> <seconds> <clip>...

set -u

tool=$1
out=$2
seconds=$3
shift 3
mkdir -p "$out"

cpus=$(sysinfo -cpu | awk '/CPU #/ { n++ } END { print n }')

idle_ms() {
	ps -a kernel_team | awk '/^idle thread/ { sum += $NF } END { print sum }'
}

ms_now() {
	echo $(($(date +%s%N) / 1000000))
}

[ -n "${NO_HEADER:-}" ] ||
	printf "%-24s %-4s %10s %10s %10s %8s %8s\n" clip path "decode_fps" \
		"decode_cpu" "play_drop" "play_cpu" "frames"
for clip in "$@"; do
	name=$(basename "$clip")
	for mode in ${MODES:-0 1}; do
		if [ $mode = 1 ]; then path=hw; else path=sw; fi
		log="$out/$name.$path"

		: >"$log.bench"
		for run in 1 2 3; do
			MEDIA_VULKAN_VIDEO=$mode MEDIA_VULKAN_VIDEO_DEBUG=1 "$tool" --bench \
				"$clip" >>"$log.bench" 2>>"$log.bench.err"
		done
		fps=$(awk -F'fps=' '/^frames=/ { split($2, a, " "); print a[1] }' \
			"$log.bench" | sort -n | sed -n 2p)
		cpu=$(awk -F'cpu_percent=' '/^frames=/ { print $2 }' "$log.bench" \
			| sort -n | sed -n 2p)
		frames=$(awk '/^frames=/ { sub("frames=", "", $1); print $1; exit }' \
			"$log.bench")

		idle0=$(idle_ms)
		t0=$(ms_now)
		MEDIA_VULKAN_VIDEO=$mode MEDIA_VULKAN_VIDEO_DEBUG=1 \
			/boot/system/apps/MediaPlayer "$clip" >"$log.play" 2>&1 &
		player=$!
		sleep "$seconds"
		idle1=$(idle_ms)
		t1=$(ms_now)
		kill $player 2>/dev/null
		wait $player 2>/dev/null
		sleep 1

		dropped=$(grep -c 'dropped frame' "$log.play")
		wall=$((t1 - t0))
		# guest CPU in percent of one CPU (400 = four CPUs busy)
		playCpu=$(awk -v w=$wall -v n=$cpus -v i=$((idle1 - idle0)) \
			'BEGIN { printf "%.0f", 100 * (w * n - i) / w }')
		printf "%-24s %-4s %10s %10s %10s %8s %8s\n" "$name" $path "$fps" \
			"$cpu" "$dropped" "$playCpu" "$frames"
	done
done

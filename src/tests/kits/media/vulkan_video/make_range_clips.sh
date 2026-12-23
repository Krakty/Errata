#!/bin/bash
# Copyright 2026, RenkuOS.
# All rights reserved. Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Makes the test clips for the colour range and matrix of decoded video:
# 60 frames of FFmpeg's testsrc2 at 1280x720 per clip, tagged in the
# bitstream as full ("pc") or limited ("tv") range with a BT.601, BT.709 or
# BT.2020 matrix, for H.264, HEVC (8 and 10 bit), VP9 and AV1.  Needs an
# ffmpeg with libx264, libx265, libvpx-vp9 and libsvtav1 (run it on the
# build host).  run_media_conformance.sh must find the software and the
# Vulkan Video path of the ffmpeg plugin in agreement on every one of them.
#
# Usage: make_range_clips.sh <out dir>
set -eu
out=$1; mkdir -p "$out"
src="testsrc2=s=1280x720:r=30,format=gbrp"
enc() { # name range(tv|pc) matrix pixfmt codec-args...
	local name=$1 range=$2 matrix=$3 pixfmt=$4; shift 4
	local prim=$matrix trc=$matrix
	case $matrix in
	bt709) ;;
	smpte170m) ;;
	bt2020nc) prim=bt2020; trc=bt2020-10 ;;
	esac
	echo "+ $name: range=$range matrix=$matrix $pixfmt $*"
	ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -frames:v 60 \
		-vf "scale=out_range=$range:out_color_matrix=${matrix/bt2020nc/bt2020}:flags=bicubic+accurate_rnd+full_chroma_int,format=$pixfmt" \
		-color_range "$range" -colorspace "$matrix" -color_primaries "$prim" \
		-color_trc "$trc" -an "$@" "$out/$name" 2> /dev/null
}
x264="-c:v libx264 -preset medium -crf 18 -g 30 -bf 2"
x265="-c:v libx265 -preset medium -crf 20 -g 30 -x265-params log-level=error"
vp9="-c:v libvpx-vp9 -crf 24 -b:v 0 -g 30 -deadline good -cpu-used 4"
av1="-c:v libsvtav1 -preset 8 -crf 28 -g 30 -svtav1-params"
enc r_h264_full_bt601_720p.mkv  pc smpte170m yuvj420p $x264
enc r_h264_full_bt709_720p.mkv  pc bt709     yuvj420p $x264
enc r_h264_tv_bt709_720p.mkv    tv bt709     yuv420p  $x264
enc r_h264_tv_bt601_720p.mkv    tv smpte170m yuv420p  $x264
enc r_h264_tv_bt2020_720p.mkv   tv bt2020nc  yuv420p  $x264
enc r_hevc_full_bt709_720p.mkv  pc bt709     yuvj420p $x265:range=full
enc r_hevc_tv_bt2020_720p.mkv   tv bt2020nc  yuv420p  $x265
enc r_hevc_main10_tv_bt2020_720p.mkv tv bt2020nc yuv420p10le $x265
enc r_hevc_main10_full_bt2020_720p.mkv pc bt2020nc yuv420p10le $x265:range=full
enc r_vp9_full_bt709_720p.webm  pc bt709     yuv420p  $vp9
enc r_vp9_tv_bt2020_720p.webm   tv bt2020nc  yuv420p  $vp9
enc r_av1_full_bt709_720p.mkv   pc bt709     yuv420p  $av1 color-range=1
enc r_av1_tv_bt2020_720p.mkv    tv bt2020nc  yuv420p  $av1 color-range=0
for f in "$out"/r_*; do
	echo "$(basename "$f"): $(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,profile,pix_fmt,color_range,color_space,color_primaries,color_transfer -of csv=p=0 "$f")"
done
( cd "$out" && sha256sum r_* > SHA256SUMS )

#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19531: in icon view, the End key scrolled a Tracker window
# only one page down instead of to the end.
#
# This test runs on the host of a QEMU guest: it types into the guest
# through the QEMU monitor, controls the guest through ssh, and reads the
# position of the window's vertical scroll bar knob from a screen dump
# (ImageMagick). It assumes the default look and a 1280x800 screen.
#
# Usage: icon_view_end_key_test.sh <QEMU monitor socket> <ssh command...>
monitor=$1
shift
ssh=("$@")
dump=$(mktemp -d "${TMPDIR:-$PWD}/icon_view_end_key.XXXXXX")
trap 'rm -rf "$dump"' EXIT

mon() { echo "$1" | socat - UNIX-CONNECT:"$monitor" > /dev/null; }

# Prints the offset of the first row of the scroll bar knob's fill from the top of the
# scroll bar track (window frame 100,100 - 700,500: the bar is at x 693,
# its track from y 140 to 480).
knob_top() {
	mon "screendump $dump/screen.ppm"
	sleep 1
	magick "$dump/screen.ppm" -crop 1x340+693+140 -depth 8 txt:- \
		| awk -F'[ ,:]+' 'NR > 1 && /srgb\(225,225,225\)/ { print $2; exit }'
}

"${ssh[@]}" "open /boot/system/bin; sleep 3;
	hey Tracker set Frame of Window bin to 'BRect(100,100,700,500)' > /dev/null"
sleep 1
mon "sendkey alt-1"
sleep 1
mon "sendkey home"
sleep 1
top=$(knob_top)
mon "sendkey end"
sleep 1
end=$(knob_top)
"${ssh[@]}" "hey Tracker quit Window bin > /dev/null"

echo "knob top after Home: $top, after End: $end (track length 340)"
if [ -n "$end" ] && [ "$end" -gt 250 ]; then
	echo "PASS: End scrolled to the end"
	exit 0
fi
echo "FAIL: End did not scroll to the end"
exit 1

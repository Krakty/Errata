#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #17343: zooming a DiskProbe window made it as high as a whole
# block of data needs (32 lines), also for a file of a few bytes, which left
# most of the window empty.
#
# Runs in the guest: opens a file of 36 bytes (3 lines) and a file of 4096
# bytes in the given DiskProbe, sends B_ZOOM to each window with
# window_message (src/tests/misc) and reads the heights of the window and of
# the data view with hey. The window of the short file must stay at least
# 100 pixels lower than the one of the long file, and zooming the long
# file must still show a whole block (at least 32 lines of 10 pixels).
#
# Usage: zoom_short_file_test.sh [DiskProbe path] [window_message path]
# DiskProbe must be found by hey under the name of the given file.

diskprobe="${1:-/boot/system/apps/DiskProbe}"
window_message="${2:-window_message}"
name=$(basename "$diskprobe")
dir=/tmp/zoom_short_file_test.$$

# $1: property owner (e.g. "Window short"); prints the height of its frame
height()
{
	hey -t 5 "$name" get Frame of $1 2> /dev/null \
		| sed -n 's/.*BRect(\([-0-9.]*\), \([-0-9.]*\), \([-0-9.]*\), \([-0-9.]*\)).*/\2 \4/p' \
		| awk '{ print int($2 - $1) }'
}

hey -t 5 "$name" quit > /dev/null 2>&1
sleep 1
mkdir -p $dir
printf '%036d' 0 > $dir/short
printf '%04096d' 0 > $dir/long

for file in short long; do
	"$diskprobe" $dir/$file > /dev/null 2>&1 < /dev/null &
	sleep 3
	"$window_message" "$name" $file BWZM > /dev/null
	sleep 1
	eval ${file}_window=$(height "Window $file")
	eval ${file}_view=$(height "View dataView of Window $file")
	hey -t 5 "$name" quit > /dev/null 2>&1
	sleep 1
done
rm -rf $dir

echo "zoomed window of 36 bytes: $short_window high, data view $short_view"
echo "zoomed window of 4096 bytes: $long_window high, data view $long_view"

if [ -z "$short_window" ] || [ -z "$long_window" ] || [ -z "$long_view" ]; then
	echo "FAIL (no window)"
	exit 1
fi
if [ "$long_view" -lt 320 ]; then
	echo "FAIL (the long file's window does not show a whole block)"
	exit 1
fi
if [ "$short_window" -gt $((long_window - 100)) ]; then
	echo "FAIL (the short file's window is zoomed as for a whole block)"
	exit 1
fi
echo PASS

#!/bin/sh
#
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Ticket #20518: a notification with a big icon (PowerStatus sends the bitmap
# its translator gives it) was shown with the icon at its full size, making
# the notification window as tall as the icon. The notification_server now
# scales such an icon down to a large icon (32 pixels at a 12 point font).
#
# The test sends a notification with a 256 x 256 icon and checks that the
# notification window stays well below 256 pixels in height. Run it in a
# desktop session (it needs the notification_server and "hey").

size=256
dir=$(mktemp -d /tmp/notification_icon_size_test.XXXXXX) || exit 2
icon=$dir/big_icon.ppm
trap 'rm -rf "$dir"' EXIT

# a binary PPM: grey square of $size x $size pixels
printf 'P6\n%d %d\n255\n' $size $size > "$icon"
head -c $((size * size * 3)) /dev/zero | tr '\0' '\200' >> "$icon"

notify --group "icon size test" --messageID icon_size_test --timeout 30 \
	--title "Big icon" --icon "$icon" "This notification has a $size pixel icon." \
	|| { echo "FAIL: notify failed"; exit 1; }
sleep 1

frame=$(hey application/x-vnd.Haiku-notification_server \
	get Frame of Window 0 | grep -o 'BRect(.*)')
echo "notification window: $frame"
if [ -z "$frame" ]; then
	echo "FAIL: no notification window frame"
	exit 1
fi
height=$(echo "$frame" | sed 's/BRect(\(.*\))/\1/' \
	| awk -F', *' '{ printf "%d", $4 - $2 }')

if [ "$height" -ge $size ]; then
	echo "FAIL: window is $height pixels high, the icon is not scaled"
	exit 1
fi
echo "ok: window is $height pixels high"
exit 0

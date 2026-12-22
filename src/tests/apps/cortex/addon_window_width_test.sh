#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #9084: Cortex's "Media add-ons" window opened too narrow for the
# names of the add-ons, which were cut off at its right edge.
#
# Host-driven: starts the given Cortex on the guest with fresh settings, makes
# the "Media add-ons" window tall enough to show all items (keeping its
# width), moves the pointer away, takes a screenshot through QMP and looks
# for text pixels in the last 4 pixel columns of the list, next to the
# scroll bar.
# Passes if there are none.
#
# Usage: addon_window_width_test.sh "<guest ssh command>" <QMP socket>
#	<Cortex path in the guest> <host work directory>
# The guest needs a USB tablet; needs socat and ImageMagick on the host.

ssh="$1"
qmp="$2"
cortex="${3:-/boot/system/demos/Cortex}"
work="${4:-.}"

frame=$($ssh "hey Cortex quit > /dev/null 2>&1; sleep 1;
	rm -rf /boot/home/config/settings/Cortex;
	$cortex > /dev/null 2>&1 < /dev/null & sleep 6;
	hey Cortex get Frame of Window 'Media add-ons'" < /dev/null \
	| sed -n 's/.*BRect(\(.*\)).*/\1/p' | tr -d ' ')
echo "Media add-ons window frame: $frame"
left=$(echo "$frame" | cut -d, -f1 | cut -d. -f1)
top=$(echo "$frame" | cut -d, -f2 | cut -d. -f1)
right=$(echo "$frame" | cut -d, -f3 | cut -d. -f1)
if [ -z "$right" ]; then
	echo "FAIL: no Media add-ons window"
	exit 1
fi

$ssh "hey Cortex set Frame of Window 'Media add-ons' to \
	'BRect($left,$top,$right,$((top + 420)))' > /dev/null; sleep 1" < /dev/null
# pointer to the bottom right corner (tablet axes 0..32767), then screenshot
{
	echo '{"execute": "qmp_capabilities"}'
	echo '{"execute": "input-send-event", "arguments": {"events": [
		{"type": "abs", "data": {"axis": "x", "value": 32767}},
		{"type": "abs", "data": {"axis": "y", "value": 32767}}]}}'
	sleep 1
	echo "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/cortex.ppm\"}}"
	sleep 1
} | socat - UNIX-CONNECT:"$qmp" > /dev/null
magick "$work/cortex.ppm" "$work/cortex.png"
rm -f "$work/cortex.ppm"

$ssh "hey Cortex quit > /dev/null 2>&1; rm -rf /boot/home/config/settings/Cortex" \
	< /dev/null

# the list ends where the scroll bar begins
listRight=$((right - 14))
dark=$(magick "$work/cortex.png" -crop 4x400+$((listRight - 4))+$((top + 2)) +repage \
	-fx 'r < 0.4 && g < 0.4 && b < 0.4 ? 1 : 0' \
	-format '%[fx:round(mean*w*h)]' info:)
echo "text pixels at the right edge of the list: $dark"

if [ "$dark" -eq 0 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: add-on names are cut off"
exit 1

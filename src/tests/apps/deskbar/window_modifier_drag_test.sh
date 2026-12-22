#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #8863: dragging the Deskbar with Control+Command (Ctrl+Alt on a PC
# keyboard) held did not move it.
#
# TBarView::MouseDown() starts the drag when the window modifiers are held,
# but app_server took such clicks for itself (they move any window by its
# whole area) and, as the Deskbar window is not movable, did nothing with
# them; the Deskbar only saw the click where it covered a border.
#
# Host-driven: runs the given Deskbar on the guest, holds Control and Alt
# through QMP, drags from the left end of the tray (top right corner) to the
# bottom left corner of the screen with the USB tablet, and compares the
# light (menu background) pixels in the two corners. Passes if the Deskbar
# moved. The Deskbar settings are restored afterwards.
#
# Usage: window_modifier_drag_test.sh "<guest ssh command>" <QMP socket>
#	<Deskbar path in the guest> <host work directory>
# The guest screen must be 1280x800 with a USB tablet and the Deskbar in its
# default place (top right); needs socat and ImageMagick on the host.

ssh="$1"
qmp="$2"
deskbar="${3:-/boot/system/Deskbar}"
work="${4:-.}"

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.05
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

move()
{
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	printf '{"execute": "input-send-event", "arguments": {"events": [%s, %s]}}' \
		"{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}}" \
		"{\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}"
}

button()
{
	printf '{"execute": "input-send-event", "arguments": {"events": [%s]}}' \
		"{\"type\": \"btn\", \"data\": {\"button\": \"left\", \"down\": $1}}"
}

key()
{
	# $1: qcode, $2: true (down) or false (up)
	printf '{"execute": "input-send-event", "arguments": {"events": [%s]}}' \
		"{\"type\": \"key\", \"data\": {\"down\": $2, \"key\": {\"type\": \"qcode\", \"data\": \"$1\"}}}"
}

light()
{
	# $1: crop geometry; counts the light grey and white pixels
	magick "$work/screen.png" -crop "$1" +repage \
		-fx 'r > 0.8 && g > 0.8 && b > 0.8 ? 1 : 0' \
		-format '%[fx:round(mean*w*h)]' info:
}

settings=/boot/home/config/settings/deskbar/settings

# Stop the launch_daemon job first, or it starts the installed Deskbar again
# at once and the one under test quits (single launch).
$ssh "cp $settings $settings.drag-test;
	launch_roster stop x-vnd.be-tskb > /dev/null 2>&1;
	hey Deskbar quit > /dev/null 2>&1; sleep 2;
	$deskbar > /dev/null 2>&1 < /dev/null & sleep 5" < /dev/null

startX=1148
startY=36
endX=20
endY=790
qmp "$(key ctrl true)" "$(key alt true)" "$(move $startX $startY)"
sleep 0.3
set -- "$(button true)"
steps=30
i=1
while [ $i -le $steps ]; do
	set -- "$@" "$(move $((startX + (endX - startX) * i / steps)) \
		$((startY + (endY - startY) * i / steps)))"
	i=$((i + 1))
done
qmp "$@"
sleep 0.5
qmp "$(button false)" "$(key alt false)" "$(key ctrl false)" "$(move 640 400)"
sleep 1.5

qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/screen.ppm\"}}"
magick "$work/screen.ppm" "$work/screen.png"
rm -f "$work/screen.ppm"

topRight=$(light 200x80+1080+0)
bottomLeft=$(light 200x80+0+720)
echo "light pixels: top right $topRight, bottom left $bottomLeft"

# put the Deskbar back where it was
$ssh "hey Deskbar quit > /dev/null 2>&1; sleep 2;
	mv $settings.drag-test $settings;
	launch_roster start x-vnd.be-tskb > /dev/null 2>&1" < /dev/null

if [ "$bottomLeft" -gt 1000 ] && [ "$topRight" -lt 1000 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: the Deskbar did not move"
exit 1

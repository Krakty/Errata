#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #3076: after a file was dragged onto the Deskbar's leaf, held there
# until the menu opened, and dropped, the next click on the leaf opened the
# menu with its items disabled, as during a drag.
#
# The drop ends the drag inside the menu without reaching a target, so the
# Deskbar kept its cached drag message; TDeskbarMenu::AttachedToWindow() saw
# it and set the menu up for dropping again.
#
# Host-driven: runs the given Deskbar on the guest, drags a desktop icon onto
# the leaf with the USB tablet (QMP input-send-event), waits there, drops,
# clicks the leaf and looks at the first menu item ("About this system") in a
# screenshot. Passes if its label is drawn in black (enabled), not grey.
#
# Usage: drop_on_leaf_test.sh "<guest ssh command>" <QMP socket>
#	<Deskbar path in the guest> <host work directory> [<icon x> <icon y>]
# The icon defaults to "Quick Tour" on the desktop of the lane B image. The
# guest screen must be 1280x800 with a USB tablet, the Deskbar in its default
# place (top right); needs socat and ImageMagick on the host.

ssh="$1"
qmp="$2"
deskbar="${3:-/boot/system/Deskbar}"
work="${4:-.}"
iconX="${5:-345}"
iconY="${6:-40}"
leafX=1210
leafY=14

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

# Stop the launch_daemon job first, or it starts the installed Deskbar again
# at once and the one under test quits (single launch).
$ssh "launch_roster stop x-vnd.be-tskb > /dev/null 2>&1;
	hey Deskbar quit > /dev/null 2>&1; sleep 2;
	$deskbar > /dev/null 2>&1 < /dev/null & sleep 5;
	ps | grep -c '^$deskbar ' > /dev/null || echo 'Deskbar did not start'" \
	< /dev/null

# drag the icon onto the leaf in small steps (in one QMP session, 50 ms
# apart), wait for the menu, drop
qmp "$(move $iconX $iconY)"
sleep 0.3
set -- "$(button true)"
steps=30
i=1
while [ $i -le $steps ]; do
	set -- "$@" "$(move $((iconX + (leafX - iconX) * i / steps)) \
		$((iconY + (leafY - iconY) * i / steps)))"
	i=$((i + 1))
done
qmp "$@"
sleep 3
qmp "$(button false)"
sleep 1
# close the menu if it is still open
qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "esc"}]}}'
sleep 1

# click the leaf
qmp "$(button true)" "$(button false)"
sleep 1.5
qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/menu.ppm\"}}"
magick "$work/menu.ppm" "$work/menu.png"
rm -f "$work/menu.ppm"
qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "esc"}]}}'

# "About this system" is the first item, left of the leaf
dark=$(magick "$work/menu.png" -crop 130x16+980+6 +repage \
	-fx 'r < 0.3 && g < 0.3 && b < 0.3 ? 1 : 0' \
	-format '%[fx:round(mean*w*h)]' info:)
echo "dark (enabled label) pixels in the first menu item: $dark"

if [ "$dark" -gt 20 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: the menu items are disabled"
exit 1

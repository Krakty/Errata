#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #14876: a right click on an empty LaunchBox button showed no context
# menu, so an empty button could not be removed (or cleared).
#
# LaunchButton::MouseDown() only showed the menu when IsInside(), but
# BIconButton does not track the pointer for a button without an icon, so an
# empty button was never "inside".
#
# Host-driven: starts the given LaunchBox on the guest with default settings,
# adds an empty button through the context menu of the first button, right
# clicks the empty button with the USB tablet (QMP input-send-event) and
# looks for the menu in a screenshot. The LaunchBox settings are restored
# afterwards.
#
# Usage: empty_button_menu_test.sh "<guest ssh command>" <QMP socket>
#	<LaunchBox path in the guest> <host work directory>
# The guest screen must be 1280x800 with a USB tablet; needs socat and
# ImageMagick on the host.

ssh="$1"
qmp="$2"
launchbox="${3:-/boot/system/apps/LaunchBox}"
work="${4:-.}"

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.1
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
	# $1: left or right, $2: true (down) or false (up)
	printf '{"execute": "input-send-event", "arguments": {"events": [%s]}}' \
		"{\"type\": \"btn\", \"data\": {\"button\": \"$1\", \"down\": $2}}"
}

click()
{
	# $1, $2: position, $3: left or right
	qmp "$(move $1 $2)"
	sleep 0.3
	qmp "$(button $3 true)" "$(button $3 false)"
}

settings=/boot/home/config/settings/LaunchBox
$ssh "hey LaunchBox quit > /dev/null 2>&1; sleep 1;
	rm -rf $settings.test; [ -d $settings ] && mv $settings $settings.test;
	$launchbox > /dev/null 2>&1 < /dev/null & sleep 4;
	hey LaunchBox set Frame of Window 0 to 'BRect(50,50,97,342)' > /dev/null;
	sleep 1" < /dev/null

# "Add button here" in the context menu of the first button
click 72 80 right
sleep 1
click 100 90 left
sleep 1

# right click the new, empty button
qmp "$(move 72 75)"
sleep 0.5
click 72 78 right
sleep 1
qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/menu.ppm\"}}"
magick "$work/menu.ppm" "$work/menu.png"
rm -f "$work/menu.ppm"
qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "esc"}]}}'

$ssh "hey LaunchBox quit > /dev/null 2>&1; sleep 1; rm -rf $settings;
	[ -d $settings.test ] && mv $settings.test $settings" < /dev/null

# menu background (light grey) right of and below the click
grey=$(magick "$work/menu.png" -crop 140x60+110+85 +repage \
	-fx 'r > 0.78 && r < 0.9 && abs(r - b) < 0.03 && abs(r - g) < 0.03 ? 1 : 0' \
	-format '%[fx:round(mean*w*h)]' info:)
echo "menu-coloured pixels next to the empty button: $grey"

if [ "$grey" -gt 2000 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: no context menu for the empty button"
exit 1

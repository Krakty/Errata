#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #11397: a selected window item in the Deskbar's expanded team list
# was filled with a tint of the menu background, not with the "Selected menu
# item background" colour of Appearance, while its label was drawn in the
# "Selected menu item text" colour. With e.g. a blue selection and white
# text the label became white on light grey.
#
# Host-driven: runs the given Deskbar on the guest with the application
# expander on and new applications expanded, sets the selected menu item
# background to a blue (0000c8) that nothing else on the screen has, opens a
# Tracker window, presses the left button on its item below the Tracker item
# (QMP input-send-event, USB tablet) and counts the pixels of that blue in a
# screenshot taken while the button is down. Passes if the item is filled
# with it. The colour and the Deskbar settings are restored afterwards.
#
# Usage: window_item_selected_colour_test.sh "<guest ssh command>"
#	<QMP socket> <Deskbar path in the guest>
#	<DeskbarTestHelper path in the guest> <host work directory>
# The guest screen must be 1280x800 with a USB tablet, the Deskbar in its
# default place (top right) and Tracker the first application in it; needs
# socat and ImageMagick on the host. The work directory must be an absolute
# path that QEMU can write to.

ssh="$1"
qmp="$2"
deskbar="${3:-/boot/system/Deskbar}"
helper="${4:-/boot/home/DeskbarTestHelper}"
work="${5:-$PWD}"

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.2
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

settings=/boot/home/config/settings/deskbar/settings
signature=application/x-vnd.Be-TSKB
color=B_MENU_SELECTED_BACKGROUND_COLOR

# Stop the launch_daemon job first, or it starts the installed Deskbar again
# at once and the one under test quits (single launch). Quit by signature:
# the Deskbar under test may have another file name.
oldColor=$($ssh "cp $settings $settings.colour-test;
	launch_roster stop x-vnd.be-tskb > /dev/null 2>&1;
	hey $signature quit > /dev/null 2>&1; sleep 2;
	$helper settings $settings superExpando expandNewTeams;
	open /boot/home; sleep 2;
	$deskbar > /dev/null 2>&1 < /dev/null & sleep 5;
	$helper color $color 0000c8; sleep 2" < /dev/null)
echo "selected menu item background was $oldColor, now 0000c8"

# the first window item is right below the Tracker item
itemX=1220
itemY=80
qmp "$(move 640 400)" "$(move $itemX $itemY)" "$(button true)"
sleep 1
qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/screen.ppm\"}}"
qmp "$(button false)" "$(move 640 400)"

magick "$work/screen.ppm" -crop 300x260+980+0 +repage "$work/screen.png"
rm -f "$work/screen.ppm"
blue=$(magick "$work/screen.png" -fill black +opaque '#0000c8' \
	-fill white -opaque '#0000c8' -format '%[fx:round(mean*w*h)]' info:)
echo "pixels in the selected colour: $blue"

$ssh "$helper color $color $oldColor > /dev/null;
	hey $signature quit > /dev/null 2>&1; sleep 2;
	mv $settings.colour-test $settings;
	hey Tracker quit Window home > /dev/null 2>&1;
	launch_roster start x-vnd.be-tskb > /dev/null 2>&1" < /dev/null

if [ "${blue:-0}" -gt 1000 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

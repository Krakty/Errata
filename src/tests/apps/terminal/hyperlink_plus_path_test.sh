#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #13596: with Command held, Terminal underlines the path under the
# pointer as a link, but not a path with a '+' in it, such as "c++": '+'
# ended the word.
#
# Host-driven: starts the given Terminal on the guest printing the path of an
# existing folder "c++", holds Command (Alt in QEMU) and moves the pointer
# onto "c++" with the USB tablet (QMP input-send-event), and counts the
# link-coloured (blue) pixels of the line in a screenshot.
#
# Usage: hyperlink_plus_path_test.sh "<guest ssh command>" <QMP socket>
#	<Terminal path in the guest> <host work directory>
# The guest screen must be 1280x800 with a USB tablet; needs socat and
# ImageMagick on the host. The Terminal is killed with -9 at the end, which
# avoids waiting on the window close.

ssh="$1"
qmp="$2"
terminal="${3:-/boot/system/apps/Terminal}"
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

alt()
{
	printf '{"execute": "input-send-event", "arguments": {"events": [%s]}}' \
		"{\"type\": \"key\", \"data\": {\"down\": $1, \"key\": {\"type\": \"qcode\", \"data\": \"alt\"}}}"
}

dir=/boot/home/hyperlink-plus-test
$ssh "rm -rf $dir; mkdir -p '$dir/c++'; touch '$dir/c++/main.cpp';
	$terminal /bin/sh -c 'echo $dir/c++/main.cpp; sleep 60' \
		> /dev/null 2>&1 < /dev/null &
	echo \$! > $dir/team; sleep 3;
	hey Terminal set Frame of Window 0 to 'BRect(100,100,800,400)'" \
	< /dev/null > /dev/null
sleep 1

# Activate the window, then hold Command over the "c++" component
# (characters 31-33 of the line, about 7 pixels each).
qmp "$(move 400 300)"
qmp '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
	'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
sleep 0.5
qmp "$(move 340 128)" "$(alt true)" "$(move 342 128)"
sleep 1
qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/line.ppm\"}}" \
	"$(alt false)"
magick "$work/line.ppm" -crop 600x16+100+121 +repage "$work/line.png"
rm -f "$work/line.ppm"

$ssh "kill -9 \$(cat $dir/team); rm -rf $dir" < /dev/null

blue=$(magick "$work/line.png" -crop 400x16+0+0 \
	-fx 'b > 0.6 && r < 0.3 && g < 0.4 ? 1 : 0' \
	-format '%[fx:round(mean*w*h)]' info:)
echo "link-coloured pixels on the line of the c++ path: $blue"

if [ "$blue" -gt 100 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: the path with '+' is not shown as a link"
exit 1

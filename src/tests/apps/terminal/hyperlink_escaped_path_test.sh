#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #18820: with Command held, Terminal underlines paths under the
# pointer as links, but not paths with shell escapes as "ls" prints them,
# such as "/dir/foo-\[bar\]/baz".
#
# Host-driven: starts Terminal on the guest printing such a path, holds
# Command (Alt in QEMU) through the QEMU monitor, moves the pointer onto the
# path with gui.py (QMP tablet) and counts the link-coloured (blue) pixels
# of the line in a screenshot.
#
# Usage: hyperlink_escaped_path_test.sh "<guest ssh command>" <monitor socket>
#	<gui.py command> [<Terminal path>]
#	gui.py command: e.g. "python3 .../gui.py 3" (needs click/move/shot)
# Needs socat and ImageMagick on the host.

ssh="$1"
monitor="$2"
gui="$3"
terminal="${4:-/boot/system/apps/Terminal}"
work=${TMPDIR:-$HOME}/hyperlink-escaped-path-test.$$
mkdir -p "$work"

dir=/boot/home/hyperlink-test
$ssh "rm -rf $dir; mkdir -p '$dir/foo-[bar]'; touch '$dir/foo-[bar]/baz';
	$terminal /bin/sh -c 'printf \"%s\\n\" \"$dir/foo-\\\\[bar\\\\]/baz\";
		sleep 60' > /dev/null 2>&1 &
	echo \$! > $dir/team; sleep 3;
	hey Terminal set Frame of Window 0 to 'BRect(100,100,800,400)'" \
	< /dev/null > /dev/null

$gui click 400 300
$gui move 300 128
echo "sendkey shift" | socat - UNIX-CONNECT:"$monitor" > /dev/null
(echo "sendkey alt 3000" | socat - UNIX-CONNECT:"$monitor" > /dev/null) &
sleep 0.3
$gui move 302 128
sleep 1
$gui shot "$work/line.png" crop 600x16+100+121
wait

$ssh "kill -9 \$(cat $dir/team); rm -rf $dir" < /dev/null

# link colour is blue: count clearly blue pixels (not the colour fringes of
# subpixel antialiasing) left of the
# pointer (at x 202 of the crop), which is blue-ish itself
blue=$(magick "$work/line.png" -crop 180x16+0+0 -fx 'b > 0.6 && r < 0.3 && g < 0.4 ? 1 : 0' -format '%[fx:round(mean*w*h)]' info:)
[ -n "$KEEP_SHOT" ] && cp "$work/line.png" "$KEEP_SHOT"
rm -rf "$work"
echo "link-coloured pixels on the escaped path's line: $blue"

if [ "$blue" -gt 100 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: the escaped path is not shown as a link"
exit 1

#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #16183: ShowImage's default window frame was a fixed 400 by 300
# pixels, whatever the font size. At a HiDPI font size the menu bar, the
# tool bar and the scroll bars take up most of such a window.
#
# Runs in the guest. Moves ShowImage's settings away, so that the default
# frame is used, and opens a picture with the given ShowImage once at a
# plain font size of 12 and once at 24, asking the window for its frame with
# hey. Passes if the window is 400 by 300 at 12 and twice that at 24. The
# font size and the settings are restored afterwards.
#
# The picture is a screenshot it takes.
#
# Usage: default_frame_font_scale_test.sh [ShowImage path
#	[ShowImagePlainFontSizeHelper path]]

showimage="${1:-/boot/system/apps/ShowImage}"
helper="${2:-/boot/home/ShowImagePlainFontSizeHelper}"
picture=/boot/home/default_frame_font_scale_test.png
	# the window title is this path
settings=/boot/home/config/settings/ShowImage_settings

screenshot -s -f png "$picture" || exit 1

[ -f "$settings" ] && mv "$settings" "$settings.frame-test"
oldSize=$("$helper") || exit 1

# $1: font size; prints the width and height of the window
size()
{
	"$helper" $1 > /dev/null
	sleep 1
	"$showimage" "$picture" > /dev/null 2>&1 &
	team=$!
	frame=
	for i in $(seq 20); do
		sleep 1
		frame=$(hey $team get Frame of Window "$picture" \
			2> /dev/null | sed -n 's/.*: BRect(\(.*\))/\1/p' | tr -d ,)
		[ -n "$frame" ] && break
	done
	kill -9 $team 2> /dev/null
	wait $team 2> /dev/null
	rm -f "$settings"
	echo "$frame" | awk '{ print $3 - $1, $4 - $2 }'
}

normal=$(size 12)
large=$(size 24)
"$helper" $oldSize > /dev/null
[ -f "$settings.frame-test" ] && mv "$settings.frame-test" "$settings"
rm -f "$picture"

echo "window size at font size 12: $normal, at 24: $large"
if [ "$normal" = "400 300" ] && [ "$large" = "800 600" ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

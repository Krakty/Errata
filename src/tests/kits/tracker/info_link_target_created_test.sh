#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #11037: the info window of a broken symlink kept showing the
# link as "(broken)" after its target was created.
#
# This test runs on the host of a QEMU guest: it controls the guest through
# ssh, sends input and takes screen dumps through QMP (qmp_input.py), and
# measures the "Link to:" line of the info window with ImageMagick. It
# assumes a 1280x800 screen and Tracker's default look. The line reads
# ".../target (broken)" before the target exists; once it is created, the
# window must drop " (broken)", which makes the line at least 30 pixels
# shorter.
#
# Usage: info_link_target_created_test.sh <QMP socket> <ssh command...>
qmp=$1
shift
ssh=("$@")
input() { python3 "$(dirname "$0")/qmp_input.py" "$qmp" "$@"; }
work=$(mktemp -d "${TMPDIR:-$PWD}/info_link_target.XXXXXX")
trap 'rm -rf "$work"' EXIT
dir=/boot/home/info_link_target_test

cleanup() {
	"${ssh[@]}" "hey Tracker quit Window 'link info' > /dev/null 2>&1;
		hey Tracker quit Window info_link_target_test > /dev/null 2>&1;
		rm -rf $dir"
}
cleanup
trap 'cleanup; rm -rf "$work"' EXIT

"${ssh[@]}" "mkdir $dir && ln -s $dir/target $dir/link && open $dir;
	for i in 1 2 3 4 5; do
		hey Tracker get Title of Window info_link_target_test \
			> /dev/null 2>&1 && break
		sleep 1
	done
	hey Tracker set Frame of Window info_link_target_test \
		to 'BRect(100,100,500,300)' > /dev/null" || exit 2

# list view, select the link by its icon, open its info window
input click 300 250 , sleep 0.5 , key alt-3 , sleep 1 \
	, click 127 147 , sleep 0.5 , key alt-i , sleep 2
"${ssh[@]}" "hey Tracker set Frame of Window 'link info' \
	to 'BRect(300,300,780,540)'" > /dev/null || exit 2
input move 900 700 , sleep 1

# Prints the right end (x) of the text on the "Link to:" line.
link_line_end() {
	input screendump "$work/screen.ppm"
	sleep 1
	magick "$work/screen.ppm" -crop 380x16+390+497 +repage -fuzz 20% \
		-trim -format "%[fx:390+page.x+w]" info:
}

before=$(link_line_end)
"${ssh[@]}" "echo hello > $dir/target"
sleep 2
after=$(link_line_end)
cp "$work/screen.ppm" "${INFO_LINK_SCREEN:-/dev/null}" 2> /dev/null

echo "Link to: line ends at x=$before before, x=$after after the target" \
	"was created"
if [ -z "$before" ] || [ -z "$after" ] || [ "$before" -lt 500 ]; then
	echo "could not find the Link to: line"
	exit 2
fi
if [ $((before - after)) -ge 30 ]; then
	echo "PASS: the info window dropped \"(broken)\""
	exit 0
fi
echo "FAIL: the info window still shows the link as broken"
exit 1

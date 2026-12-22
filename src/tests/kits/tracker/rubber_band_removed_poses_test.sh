#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #11031: Tracker crashed in BPoseView::SelectPoses() when
# files of the folder were removed while a rubber band selection was in
# progress (the selection kept pose indices that were no longer valid).
#
# This test runs on the host of a QEMU guest: it drives the guest's keyboard
# and USB tablet through QMP (qmp_input.py, absolute positions on a 1280x800
# screen) and the guest through ssh. The guest needs a usb-tablet and a QMP
# socket.
#
# Usage: rubber_band_removed_poses_test.sh <QMP socket> <ssh command...>
#   e.g. rubber_band_removed_poses_test.sh guest/qmp ssh -p 2222 user@host
qmp=$1
shift
ssh=("$@")
input() { python3 "$(dirname "$0")/qmp_input.py" "$qmp" "$@"; }

dir=/boot/home/rubber_band_test
"${ssh[@]}" "rm -rf $dir; mkdir $dir; cd $dir;
	for i in \$(seq -w 1 40); do echo \$i > f\$i; done
	open $dir; sleep 3
	hey Tracker set Frame of Window rubber_band_test to 'BRect(100,100,700,780)' > /dev/null"
tracker_team() {
	"${ssh[@]}" "ps | awk '\$1 ~ /\\/Tracker\$/ { print \$2 }'"
}
team=$(tracker_team)
sleep 1

# Switch to list view: 20 pixel rows, f01 at y 147, f30 at y 727 (window
# frame 100,100 - 700,780). Start a rubber band right of the columns on
# row f30 and drag it up and left over the rows f05 to f30.
input key alt-3 , sleep 1 , move 640 735 , sleep 0.3 , down , \
	path 640 735 640 225 40 , path 640 225 330 225 20
sleep 0.5

# Remove most of the files while the rubber band is active, then move on.
"${ssh[@]}" "cd $dir && rm f0[4-9] f[1-4]*"
sleep 1
input path 330 225 330 265 10 , path 330 265 330 225 10 , sleep 1 , up
sleep 3

# A crashed window thread leaves the team alive under the debug_server alert:
# also ask the window itself.
now=$(tracker_team)
answer=$("${ssh[@]}" "timeout 5 hey Tracker get Title of Window rubber_band_test" \
	| grep -o '"rubber_band_test"')
"${ssh[@]}" "rm -rf $dir"
echo "Tracker team before: $team, after: ${now:-none}; window answers: ${answer:-no}"
if [ -n "$team" ] && [ "$team" = "$now" ] && [ -n "$answer" ]; then
	echo "PASS: Tracker survived"
	exit 0
fi
echo "FAIL: Tracker crashed"
exit 1

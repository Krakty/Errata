#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #11031: Tracker crashed in BPoseView::SelectPoses() when
# files of the folder were removed while a rubber band selection was in
# progress (the selection kept pose indices that were no longer valid).
#
# This test runs on the host of a QEMU guest: it drives the guest's mouse
# through the QEMU monitor (a PS/2 mouse with Haiku's default speed and
# acceleration, 1280x800 screen) and the guest through ssh.
#
# Usage: rubber_band_removed_poses_test.sh <QEMU monitor socket> <ssh command...>
#   e.g. rubber_band_removed_poses_test.sh guest/monitor ssh -p 2222 user@host
monitor=$1
shift
ssh=("$@")

mon() { echo "$1" | socat - UNIX-CONNECT:"$monitor" > /dev/null; }
steps() {
	for ((i = 0; i < $1; i++)); do
		mon "mouse_move $2 $3"
		sleep 0.02
	done
}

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

# Switch to list view and move the mouse to the top left corner.
mon "sendkey alt-3"
sleep 1
steps 20 -100 -100

# Start a rubber band at the right of the rows near the bottom of the window
# and drag it up and left over the rows f05 to f30.
steps 83 4 4
steps 16 0 4
mon "mouse_button 1"
sleep 0.2
steps 75 0 -4
steps 42 -4 0
sleep 0.5

# Remove most of the files while the rubber band is active, then move on.
"${ssh[@]}" "cd $dir && rm f0[4-9] f[1-4]*"
sleep 1
steps 10 0 4
steps 10 0 -4
sleep 1
mon "mouse_button 0"
sleep 3

now=$(tracker_team)
"${ssh[@]}" "rm -rf $dir"
echo "Tracker team before: $team, after: ${now:-none}"
if [ -n "$team" ] && [ "$team" = "$now" ]; then
	echo "PASS: Tracker survived"
	exit 0
fi
echo "FAIL: Tracker crashed"
exit 1

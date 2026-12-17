#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #9764: a log file that was rotated quickly (renamed to
# "syslog.old", then created again) while its folder was open in Tracker
# could go missing from the window until the folder was reopened.
#
# This test runs on Haiku, against the running Tracker. It opens a folder,
# rotates "syslog" 20 times in a row, and checks with hey that the window
# shows both "syslog" and "syslog.old". The race does not hit every time:
# the rotation is repeated up to five times.
dir=$(mktemp -d /boot/home/rotated_file_pose_test.XXXXXX) || exit 2
name=$(basename "$dir")
trap 'hey Tracker quit Window "$name" > /dev/null 2>&1; rm -rf "$dir"' EXIT
cd "$dir" || exit 2

echo start > syslog
open "$dir"
for _ in 1 2 3 4 5; do
	hey Tracker get Title of Window "$name" > /dev/null 2>&1 && break
	sleep 1
done
sleep 1

for run in 1 2 3 4 5; do
	for i in $(seq 1 20); do
		mv syslog syslog.old
		echo "$run $i" > syslog
	done
	sleep 2
	poses=$(hey Tracker get Entry of Poses of Window "$name" \
		| sed -n 's/.*: \(\/.*\)$/\1/p' | xargs -n1 basename | sort | xargs)
	echo "run $run: window shows: $poses"
	if [ "$poses" != "syslog syslog.old" ]; then
		echo "FAIL: the window does not show both files"
		exit 1
	fi
done
echo "PASS: the window showed both files after each rotation"
exit 0

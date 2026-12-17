#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #17837: Tracker listed a broken symbolic link once more in
# its broken link list every time an entry was created in the folder.
# Removing the link took one entry out; the others pointed to the deleted
# model, and Tracker used it when the next folder was created (a crash in
# TryUpdatingBrokenLinks() or FSNotification()).
#
# Runs the given Tracker under the guarded heap, so that the use of the
# deleted model crashes at once, opens a folder with a broken link, creates
# entries, removes the link and creates a folder. Tracker must survive.
# The running Tracker is quit first and /system/Tracker started again at
# the end.
#
# Usage: broken_link_removed_test.sh <libroot_debug.so> [Tracker binary]
debugLib=${1:?Usage: $0 <libroot_debug.so> [Tracker binary]}
tracker=${2:-/system/Tracker}
dir=/boot/home/broken_link_removed_test

tracker_team() {
	ps | awk -v t="$tracker" '$1 == t { print $2 }'
}

hey Tracker quit > /dev/null 2>&1
sleep 2
LD_PRELOAD=$debugLib MALLOC_DEBUG=g "$tracker" < /dev/null > /dev/null 2>&1 &
sleep 5
team=$(tracker_team)
if [ -z "$team" ]; then
	echo "could not start $tracker"
	exit 2
fi

rm -rf "$dir"
mkdir "$dir"
ln -s missing/target "$dir/link"
open "$dir"
sleep 3
for i in 1 2 3; do
	touch "$dir/file$i"
	sleep 0.5
done
rm "$dir/link"
sleep 1
mkdir "$dir/folder"
sleep 3

now=$(tracker_team)
echo "Tracker team before: $team, after: ${now:-none}"
hey Tracker quit > /dev/null 2>&1
sleep 2
/system/Tracker < /dev/null > /dev/null 2>&1 &
rm -rf "$dir"

if [ "$team" = "$now" ]; then
	echo "PASS: Tracker survived"
	exit 0
fi
echo "FAIL: Tracker crashed"
exit 1

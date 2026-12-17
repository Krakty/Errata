#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #17026: choosing "Empty Trash" again while the Trash was
# being emptied started another "Preparing to empty Trash" operation each
# time. FSEmptyTrash() meant to start its thread only when none was running,
# but compared the result of find_thread() with B_OK, which a running
# thread's ID never is.
#
# Runs in the guest, with a running Tracker (the one under test). It moves
# a folder of 20000 files to the Trash, asks Tracker to empty it three times
# in a row ("hey Tracker delete Trash") and counts the threads that empty the
# Trash. Exits 0 when there is only one.
trash=$(finddir B_TRASH_DIRECTORY)
dir=$HOME/empty_trash_once_test
rm -rf "$dir"
mkdir -p "$dir"
for i in $(seq 1 20000); do
	: > "$dir/f$i"
done
mv "$dir" "$trash/"

for i in 1 2 3; do
	hey Tracker delete Trash > /dev/null 2>&1
	sleep 0.3
done
sleep 0.5
threads=$(ps -a 2>/dev/null | grep -c "^_tracker_empty_trash_")

# let the emptying finish
for i in $(seq 1 120); do
	ps -a 2>/dev/null | grep -q "^_tracker_empty_trash_" || break
	sleep 1
done
rm -rf "$trash/empty_trash_once_test"

echo "threads emptying the Trash after three requests: $threads"
if [ "$threads" -eq 1 ]; then
	echo "PASS"
	exit 0
fi
echo "FAIL: expected one"
exit 1

#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #12688: "Restore" did nothing for an item in the Trash when
# another entry had taken its original name in the meantime.
#
# This test runs on Haiku, against the running Tracker. It puts a file into
# the Trash the way Tracker does (moved there, original path in the
# _trk/original_path attribute), creates a new file of the same name, and
# restores the trashed one with Tracker's Restore command (sent to the Trash
# window by hey). Both files must end up in the folder, the new one as it was.
dir=$(mktemp -d /boot/home/restore_name_conflict_test.XXXXXX) || exit 2
trap 'rm -rf "$dir"; rm -f "$trash/$trashName"' EXIT
trash=$(finddir B_TRASH_DIRECTORY) || exit 2

echo old > "$dir/note"
trashName=note.$$
mv "$dir/note" "$trash/$trashName" || exit 2
addattr -t string _trk/original_path "$dir/note" "$trash/$trashName"
echo new > "$dir/note"

open "$trash"
selected=
for _ in 1 2 3 4 5 6 7 8 9 10; do
	sleep 1
	hey Tracker set Selection of Poses of Window Trash \
		to "file($trash/$trashName)" > /dev/null 2>&1
	hey Tracker get Selection of Poses of Window Trash 2> /dev/null \
		| grep -q "$trashName" && { selected=1; break; }
done
[ -n "$selected" ] || { echo "could not select $trash/$trashName"; exit 2; }
hey Tracker Tres of Poses of Window Trash > /dev/null 2>&1
sleep 2
hey Tracker quit Window Trash > /dev/null 2>&1

echo "folder after the restore:"
for f in "$dir"/*; do
	echo "  $(basename "$f"): $(cat "$f")"
done
if [ -e "$trash/$trashName" ]; then
	echo "FAIL: the file is still in the Trash"
	exit 1
fi
if [ "$(cat "$dir/note")" != new ]; then
	echo "FAIL: the restore replaced the new file"
	exit 1
fi
restored=$(grep -lx old "$dir"/* 2>/dev/null)
if [ -z "$restored" ] || catattr _trk/original_path "$restored" \
		> /dev/null 2>&1; then
	echo "FAIL: the file was not restored"
	exit 1
fi
echo "PASS: restored as $(basename "$restored") next to the new file"
exit 0

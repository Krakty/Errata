#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #4860: runs MoveFailedCopyTest (from the current directory)
# with a FAT volume as the destination. The FAT volume lives in a disk image
# under /boot/home, which is registered, initialized and mounted here, and
# removed again afterwards.
#
# Usage: move_failed_copy_test.sh [MoveFailedCopyTest binary]
test=${1:-./MoveFailedCopyTest}
image=/boot/home/move_failed_copy_test.fat
mountPoint=/move_failed_copy_test_fat
source=/boot/home/move_failed_copy_test_src

cleanup() {
	unmount "$mountPoint" 2>/dev/null
	rmdir "$mountPoint" 2>/dev/null
	[ -n "$device" ] && diskimage unregister "$device" > /dev/null 2>&1
	rm -f "$image"
	rm -rf "$source"
}
trap cleanup EXIT

rm -rf "$source"
mkdir -p "$source"
dd if=/dev/zero of="$image" bs=1M count=64 2> /dev/null
device=$(diskimage register "$image" | sed -n 's/.*"\(\/dev\/[^"]*\)".*/\1/p')
if [ -z "$device" ]; then
	echo "could not register $image"
	exit 2
fi
mkfs -q -t fat "$device" MOVETEST > /dev/null || { echo "mkfs failed"; exit 2; }
mkdir -p "$mountPoint"
mount -t fat "$device" "$mountPoint" || { echo "mount failed"; exit 2; }
mkdir "$mountPoint/dest"

"$test" "$source" "$mountPoint/dest"

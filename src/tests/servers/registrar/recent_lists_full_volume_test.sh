#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Makes a BFS volume of 8 MiB on a file and runs
# recent_lists_full_volume_test on it. Run on Haiku in a writable directory
# with 10 MiB free; the test program is taken from the directory of this
# script unless given as the first argument.
set -u
export LC_ALL=C

test=${1:-$(dirname "$0")/recent_lists_full_volume_test}
work=$(mktemp -d "$PWD/recent-lists.XXXXXX")
image=$work/disk
volume=$work/mount
mkdir "$volume"

truncate -s 8M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 2
mkfs -q -t bfs "$device" RecentLists || { diskimage unregister "$image"; exit 2; }
mount -t bfs "$device" "$volume" || { diskimage unregister "$image"; exit 2; }

"$test" "$volume"
status=$?

for ((try = 0; try < 20; try++)); do
	unmount "$volume" 2> /dev/null && break
	sleep 0.5
done
diskimage unregister "$image"
rm -rf "$work"
exit $status

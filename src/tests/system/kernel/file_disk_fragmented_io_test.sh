#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Writes a heavily fragmented file on a BFS volume inside a disk image file
# and unmounts it. A file disk device completes I/O synchronously, so writing
# back the file used to nest one iteration of do_iterative_fd_io() per group
# of eight file vecs until the kernel stack overflowed ("Double Fault" in
# "unmount" or the page writer).
#
# Run as root on Haiku in a writable directory with 100 MiB free.
set -eu
export LC_ALL=C

work=$(mktemp -d "$PWD/file-disk-io.XXXXXX")
image=$work/disk
volume=$work/mount
mkdir "$volume"
truncate -s 64M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
# The desktop may still be looking at a volume that was just mounted, which
# makes an unmount fail with "busy" for a moment.
unmount_volume()
{
	local try
	for ((try = 0; try < 20; try++)); do
		unmount "$volume" 2> /dev/null && return
		sleep 0.5
	done
	unmount "$volume"
}
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 1
trap 'diskimage unregister "$image"' EXIT
mkfs -q -t bfs -o 'block_size 2048' "$device" FragmentTest
mount -t bfs "$device" "$volume"
trap 'unmount_volume; diskimage unregister "$image"' EXIT

# Leave 6 KiB holes between 2 KiB files, so a large file gets thousands of
# separate runs.
printf -v hole '%6144s' ''
printf -v spacer '%2048s' ''
for ((i = 0; i < 4900; i++)); do
	printf %s "$hole" > "$volume/a$i"
	printf %s "$spacer" > "$volume/b$i"
done
find "$volume" -name "a[0-9]*" -type f -delete
sync

dd if=/dev/urandom of="$work/reference" bs=1M count=24 2>/dev/null
for round in 1 2 3; do
	# One dirty range that covers the whole file, written back at unmount.
	cp "$work/reference" "$volume/large"
	unmount_volume
	mount -t bfs "$device" "$volume"
	cmp "$work/reference" "$volume/large"
	echo "round $round: 24 MiB fragmented file written back and read again"
	rm "$volume/large"
done

checkfs -c "$volume" > "$work/check"
for result in "not allocated" "already set" "could be freed"; do
	grep -q "^[[:space:]]*0 blocks $result" "$work/check"
done
unmount_volume
trap - EXIT
diskimage unregister "$image"
rm "$image" "$work/reference" "$work/check"
rmdir "$volume" "$work"
echo PASS

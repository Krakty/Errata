#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Writing an attribute that does not fit into the inode creates an attribute
# directory and an attribute file. On a volume that is almost full, growing
# the attribute file then failed, the transaction was aborted with the new
# inodes still around, and BFS panicked: "transaction 1 aborted, inode ...
# still around!". The write has to fail with ENOSPC and leave the volume
# consistent.
#
# Run as root on Haiku in a writable directory with 64 MiB free. Before the
# fix, the system enters the kernel debugger.
set -u
export LC_ALL=C

work=$(mktemp -d "$PWD/bfs-attr-full.XXXXXX")
image=$work/disk
volume=$work/mount
mkdir "$volume"
truncate -s 16M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 1
cleanup() { unmount "$volume" 2>/dev/null; diskimage unregister "$image"; }
trap cleanup EXIT
mkfs -q -t bfs -o 'block_size 1024' "$device" AttrFull || exit 1
mount -t bfs "$device" "$volume" || exit 1

free_blocks()
{
	df "$volume" 2>/dev/null | sed -n 's/^ *Free Blocks:.*(\([0-9]*\) blocks)$/\1/p'
}

# Fill the volume with small files, then leave a few blocks free.
mkdir "$volume/fill"
i=0
while { printf "%1000s" x > "$volume/fill/f$i"; } 2>/dev/null; do
	i=$((i + 1))
done
rm "$volume/fill/f0" "$volume/fill/f1" "$volume/fill/f2"
sync
echo "$i files, $(free_blocks) blocks free"

failures=0
head -c 65536 /dev/zero > "$work/value"
for ((k = 10; k < 30; k++)); do
	if addattr -t raw -f "$work/value" big "$volume/fill/f$k" 2>/dev/null; then
		echo "FAIL: a 64 KiB attribute fit into $(free_blocks) free blocks"
		failures=$((failures + 1))
	fi
done
echo "PASS: 20 attribute writes that do not fit returned without a panic"

# A small attribute still goes into the inode.
addattr small value "$volume/fill/f10" \
	|| { echo "FAIL: small attribute"; failures=$((failures + 1)); }
if catattr big "$volume/fill/f11" > /dev/null 2>&1; then
	echo "FAIL: failed attribute left behind"
	failures=$((failures + 1))
fi

# With enough room, the large attribute is written.
rm "$volume/fill/f"[3-9]?? 2>/dev/null
if addattr -t raw -f "$work/value" big "$volume/fill/f12"; then
	echo "PASS: 64 KiB attribute written with $(free_blocks) blocks left"
else
	echo "FAIL: 64 KiB attribute with $(free_blocks) blocks free"
	failures=$((failures + 1))
fi

unmount "$volume"
mount -t bfs "$device" "$volume" || exit 1
checkfs -c "$volume" > "$work/check" 2>&1
grep -E 'blocks (not allocated|already set|could be freed)' "$work/check"
for result in "not allocated" "already set" "could be freed"; do
	grep -q "^[[:space:]]*0 blocks $result" "$work/check" \
		|| { echo "FAIL: checkfs $result"; failures=$((failures + 1)); }
done
cmp -n 65536 "$work/value" <(catattr -r big "$volume/fill/f12") \
	|| { echo "FAIL: attribute data"; failures=$((failures + 1)); }

unmount "$volume"
trap - EXIT
diskimage unregister "$image"
rm -rf "$work"
echo "$failures failures"
exit $((failures != 0))

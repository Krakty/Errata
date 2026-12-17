#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Run as root on Haiku in a writable directory with 100 MiB free.
# Use a file-backed volume so the allocation layout is reproducible.
set -eu
export LC_ALL=C

work=$(mktemp -d "$PWD/bfs-shrink.XXXXXX")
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
mkfs -q -t bfs -o 'block_size 2048' "$device" ShrinkTest
mount -t bfs "$device" "$volume"
trap 'unmount_volume && diskimage unregister "$image"' EXIT

# Leave alternating holes too small for large contiguous allocations.
printf -v hole '%6144s' ''
printf -v spacer '%2048s' ''
for ((i = 0; i < 4900; i++)); do
	printf %s "$hole" > "$volume/a$i"
	printf %s "$spacer" > "$volume/b$i"
done
find "$volume" -name "a[0-9]*" -type f -delete
dd if=/dev/urandom of="$work/reference" bs=1M count=16
file=$volume/large
cp "$work/reference" "$file"
sync

# Locate the start of the double indirect range on this volume.
inode=$(stat -c %i "$file")
shift=$(bfsinfo -s "$device" | awk '$1 == "ag_shift" {print $3}')
stream_range()
{
	bfsinfo -i "$device" "$((inode >> shift))" "$((inode % (1 << shift)))" \
		| awk -v field="$1" '$1 == field {print $3}'
}
base=$(stream_range max_indirect_range)
end=$(stream_range max_double_indirect_range)
if ((base <= 0 || end <= base + 2097152)); then
	echo "FAIL: file did not reach two double indirect arrays"
	exit 1
fi

# Each 4 KiB array contains 512 runs of 4 KiB. Test an array
# boundary, a run boundary, a partial run and complete removal.
for length in 2097152 4096 137 0; do
	cutoff=$((base + length))
	truncate -s "$cutoff" "$file"
	sync
	expected=$((base + (length + 4095) / 4096 * 4096))
	if ((length == 0)); then
		expected=0
	fi
	actual=$(stream_range max_double_indirect_range)
	echo "size $cutoff, double indirect end $actual, expected $expected"
	if [[ $actual != "$expected" ]]; then
		exit 1
	fi

	tail -c +$((cutoff + 1)) "$work/reference" >> "$file"
	unmount_volume
	mount -t bfs "$device" "$volume"
	cmp "$work/reference" "$file"
	checkfs -c "$volume" > "$work/check"
	grep -E 'blocks (not allocated|already set|could be freed)' "$work/check"
	for result in "not allocated" "already set" "could be freed"; do
		grep -q "^[[:space:]]*0 blocks $result" "$work/check"
	done
done
unmount_volume
trap - EXIT
diskimage unregister "$image"
rm "$image" "$work/reference" "$work/check"
rmdir "$volume" "$work"
echo PASS

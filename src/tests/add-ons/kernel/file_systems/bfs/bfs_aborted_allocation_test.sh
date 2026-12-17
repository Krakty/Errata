#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Haiku ticket #20571: a transaction that allocated or freed blocks and is
# then aborted must leave the free block count as it was.
#
# BFS frees what it allocated before it gives up, so a failing operation does
# not normally abort with blocks allocated. The test hook
# BFS_IOCTL_FAIL_NEXT_TRANSACTION makes the next transaction abort when it
# would be committed: growing a file and shrinking one are aborted that way.
# The free block count of the mounted volume must not change, and must match
# what a remount computes from the block bitmap.
#
# Run as root on Haiku in a writable directory with 64 MiB free, with a C
# compiler.
set -u
export LC_ALL=C

work=$(mktemp -d "$PWD/bfs-abort.XXXXXX")
image=$work/disk
volume=$work/mount
mkdir "$volume"

cat > "$work/fail.c" <<'EOF'
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#define BFS_IOCTL_FAIL_NEXT_TRANSACTION 14220

int
main(int argc, char** argv)
{
	int fd = open(argv[1], O_RDONLY);
	if (fd < 0 || ioctl(fd, BFS_IOCTL_FAIL_NEXT_TRANSACTION) != 0) {
		perror("BFS_IOCTL_FAIL_NEXT_TRANSACTION");
		return 1;
	}
	return 0;
}
EOF
gcc -O2 "$work/fail.c" -o "$work/fail" || exit 2

truncate -s 16M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 1
cleanup() { unmount "$volume" 2>/dev/null; diskimage unregister "$image"; }
trap cleanup EXIT
mkfs -q -t bfs -o 'block_size 1024' "$device" AbortTest || exit 1
mount -t bfs "$device" "$volume" || exit 1

free_blocks()
{
	df "$volume" 2>/dev/null | sed -n 's/^ *Free Blocks:.*(\([0-9]*\) blocks)$/\1/p'
}
remount()
{
	sync
	unmount "$volume" && mount -t bfs "$device" "$volume"
}

failures=0
# $1: what, $2: the command whose transaction is aborted
aborted()
{
	# the remount trims preallocations, so they cannot blur the count
	remount
	local before=$(free_blocks)
	"$work/fail" "$volume" || exit 2
	if "${@:2}" 2>/dev/null; then
		echo "FAIL: $1 worked although its transaction was to fail"
		failures=$((failures + 1))
		return
	fi
	local during=$(free_blocks)
	remount
	local after=$(free_blocks)
	echo "$1, aborted: $before blocks free before, $during after," \
		"$after after a remount"
	if [[ $during != "$before" || $after != "$before" ]]; then
		echo "FAIL: the aborted transaction changed the free block count"
		failures=$((failures + 1))
	fi
}

printf x > "$volume/file"
aborted "growing a file by 4 MiB" truncate -s 4M "$volume/file"
aborted "growing a file by 4 MiB" truncate -s 4M "$volume/file"
head -c 4194304 /dev/zero > "$volume/file"
aborted "shrinking a file of 4 MiB" truncate -s 1 "$volume/file"
aborted "shrinking a file of 4 MiB" truncate -s 0 "$volume/file"

# the volume still works: what the aborted operations would have done
truncate -s 1 "$volume/file" && truncate -s 4M "$volume/file" \
	|| { echo "FAIL: resizing after the aborts"; failures=$((failures + 1)); }

remount
checkfs -c "$volume" > "$work/check" 2>&1
grep -E 'blocks (not allocated|already set|could be freed)' "$work/check"
for result in "not allocated" "already set" "could be freed"; do
	grep -q "^[[:space:]]*0 blocks $result" "$work/check" \
		|| { echo "FAIL: checkfs $result"; failures=$((failures + 1)); }
done

unmount "$volume"
trap - EXIT
diskimage unregister "$image"
rm -rf "$work"
echo "$failures failures"
exit $((failures != 0))

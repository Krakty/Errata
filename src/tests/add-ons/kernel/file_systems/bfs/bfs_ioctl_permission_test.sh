#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Makes a BFS volume of 24 MiB on a file of 32 MiB (a size the volume can
# grow to without moving anything) and runs
# bfs_ioctl_permission_test on it. Run as root on Haiku in a writable
# directory with 40 MiB free; the test program is taken from the directory
# of this script unless given as the first argument.
set -u
export LC_ALL=C

test=${1:-$(dirname "$0")/bfs_ioctl_permission_test}
work=$(mktemp -d "$PWD/bfs-ioctl.XXXXXX")
image=$work/disk
volume=$work/mount
mkdir "$volume"

truncate -s 24M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 2
mkfs -q -t bfs "$device" IoctlTest || exit 2
diskimage unregister "$image"

# the same volume on a larger device
truncate -s 32M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 2
# The desktop mounts a volume it finds on a new device by itself, if it is
# set to; then the volume is used where it is.
mounted=
for ((try = 0; try < 20; try++)); do
	if mount -t bfs "$device" "$volume" 2> /dev/null; then
		mounted=$volume
		break
	fi
	mounted=$(df | awk -v device="$device" \
		'$NF == device { print path } { path = $1 }')
	[[ -n $mounted ]] && break
	sleep 0.5
done
if [[ -z $mounted ]]; then
	echo "could not mount $device"
	diskimage unregister "$image"
	exit 2
fi
volume=$mounted
chmod 755 "$volume"

"$test" "$volume" "$device" $((32 * 1024 * 1024))
status=$?

# The desktop may still be looking at a volume that was just mounted, which
# makes an unmount fail with "busy" for a moment.
for ((try = 0; try < 20; try++)); do
	unmount "$volume" 2> /dev/null && break
	sleep 0.5
done
for ((try = 0; try < 20; try++)); do
	diskimage unregister "$image" 2> /dev/null && break
	sleep 0.5
done
rm -rf "$work"
exit $status

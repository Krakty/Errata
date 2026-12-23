#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Initializing a BFS volume must not leave anything behind in the kernel.
# Volume::Initialize() creates a journal, which starts a "bfs log flusher"
# thread; the journal used to be deleted only when a volume was unmounted, so
# every "mkfs -t bfs" left one such thread and its semaphores.
#
# Run as root on Haiku in a writable directory with 40 MiB free.
set -eu
export LC_ALL=C

rounds=${1:-5}
work=$(mktemp -d "$PWD/bfs-init-leak.XXXXXX")
image=$work/disk
truncate -s 32M "$image"
device=$(diskimage register "$image" | cut -d '"' -f 2)
[[ $device == /dev/disk/virtual/files/*/raw ]] || exit 1
trap 'diskimage unregister "$image"; rm -rf "$work"' EXIT

flushers()
{
	# one per mounted BFS volume
	ps -a | grep -c '^bfs log flusher' || true
}

before=$(flushers)
for ((i = 0; i < rounds; i++)); do
	mkfs -q -t bfs "$device" LeakTest > /dev/null
done
sleep 1
after=$(flushers)

# the volume still mounts, and its own flusher goes away with it
mkdir "$work/mount"
mount -t bfs "$device" "$work/mount"
mounted=$(flushers)
for ((try = 0; try < 20; try++)); do
	unmount "$work/mount" 2> /dev/null && break
	sleep 0.5
done
sleep 1
unmounted=$(flushers)

echo "log flusher threads: $before before, $after after $rounds x mkfs," \
	"$mounted mounted, $unmounted after the unmount"
if [ "$after" -ne "$before" ] || [ "$mounted" -ne $((before + 1)) ] \
	|| [ "$unmounted" -ne "$before" ]; then
	echo "FAIL"
	exit 1
fi
echo "PASS"

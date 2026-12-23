#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
#
# Haiku ticket #15758: a disk image registered with "diskimage register" was
# not mounted, although the automounter is set to mount new volumes. The
# mount_server applied the boot-time setting (which mounts nothing after
# boot) to every device that does not report removable media, so only
# removable devices were mounted when they appeared.
#
# Runs on the guest against the running mount_server, with the automounter
# settings a fresh installation has (mount all volumes of new devices):
#  1. an image that holds a BFS volume is registered: its volume must get
#     mounted without any further action;
#  2. an empty image is registered, initialized and mounted by hand, as
#     scripts do: the automounter must leave such a device alone, or the
#     explicit mount would find the volume already mounted elsewhere.
#
# "mkfs <file>" registers the file as a disk device and leaves it
# registered. The device appeared while the file was still empty, and
# registering it again is a no-op, so the image is unregistered after mkfs
# to get the case the ticket is about: a device that appears with a file
# system on it.
#
# Usage: added_device_automount_test.sh

dir=/boot/home/added-device-automount-test
image=$dir/image
volume=AddedDeviceTest
failed=0

is_mounted()
{
	df | grep -q " $1\$" || [ -d "/$1" ]
}

wait_mounted()
{
	try=0
	while [ $try -lt 100 ]; do
		is_mounted "$1" && return 0
		sleep 0.1
		try=$((try + 1))
	done
	return 1
}

device_of()
{
	sed -n 's/.*"\(\/dev\/[^"]*\)".*/\1/p'
}

rm -rf $dir
mkdir -p $dir

# 1. an image with a file system
dd if=/dev/zero of=$image bs=1M count=16 2> /dev/null
mkfs -q -t bfs $image $volume > /dev/null 2>&1
if is_mounted $volume; then
	echo "FAIL: the volume was mounted when it was initialized"
	failed=1
	unmount /$volume
fi
diskimage unregister $image > /dev/null

device=$(diskimage register $image | device_of)
if wait_mounted $volume; then
	echo "PASS: the volume of the registered image $device was mounted"
else
	echo "FAIL: the volume of the registered image $device was not mounted"
	failed=1
fi
unmount /$volume 2> /dev/null
diskimage unregister $image > /dev/null

# 2. an empty image, initialized and mounted by hand
image2=$dir/image2
dd if=/dev/zero of=$image2 bs=1M count=16 2> /dev/null
device=$(diskimage register $image2 | device_of)
mkfs -q -t bfs $device ${volume}2 > /dev/null 2>&1
mkdir $dir/mount
if mount -t bfs $device $dir/mount; then
	echo "PASS: a device initialized by hand could be mounted by hand"
	unmount $dir/mount
else
	echo "FAIL: a device initialized by hand could not be mounted by hand"
	failed=1
	unmount /${volume}2 2> /dev/null
fi
diskimage unregister $image2 > /dev/null

rm -rf $dir

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

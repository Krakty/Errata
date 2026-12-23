#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Mounts a SquashFS image and reads its file normally and, with
# low_memory_read, with requests of 1 MiB while the kernel is low on pages.
#
# The second read entered the kernel debugger on x86_64 ("SMAP violation"):
# the file cache passes such a request through with the caller's buffer, and
# the read_pages() hook copied into it with memcpy(). That takes the system
# down, so run this where that is acceptable, and with little memory (512 MiB)
# so that using it up is quick.
#
# The image is made on the build host:
#   python3 make_squashfs_test_image.py squashfs.img
# Usage: squashfs_low_memory_read_test.sh <image file or device>
#   low_memory_read is expected next to this script.
# Exit status: 0 pass, 1 fail.

if [ $# -ne 1 ]; then
	echo "usage: $0 <image file or device>" >&2
	exit 1
fi

image=$1
tool=$(dirname "$0")/low_memory_read
dir=/tmp/squashfs_test.$$
expected=95bc9a6ed3c5a8d6ec8e25f417f3623af986e145b506a2e65dcc749e8d3e6e5c
failures=0

check() {
	# check <what> <expected> <actual>
	if [ "$2" = "$3" ]; then
		echo "PASS: $1"
	else
		echo "FAIL: $1: expected '$2', got '$3'"
		failures=$((failures + 1))
	fi
}

mkdir -p $dir || exit 1
mount -t squashfs -ro "$image" $dir
check "mount" 0 $?
check "big.bin" $expected "$(sha256sum < $dir/big.bin | cut -d' ' -f1)"
# the sum of all bytes, with enough memory
sum=$($tool $dir/big.bin 1000000000 | grep '^read ')
check "big.bin read with 1 MiB requests" "read 394216 bytes, sum 33550908" \
	"$sum"
unmount $dir
check "unmount" 0 $?

# again with nothing of the file in the cache
mount -t squashfs -ro "$image" $dir
check "mount again" 0 $?
sync
$tool $dir/big.bin 1024 > $dir.out
check "low_memory_read exit status" 0 $?
cat $dir.out
check "big.bin read while low on pages" "read 394216 bytes, sum 33550908" \
	"$(grep '^read ' $dir.out)"
check "big.bin afterwards" $expected \
	"$(sha256sum < $dir/big.bin | cut -d' ' -f1)"
unmount $dir
check "unmount again" 0 $?
rm -f $dir.out
rmdir $dir

if [ $failures -ne 0 ]; then
	echo "$failures check(s) failed"
	exit 1
fi
echo "all checks passed"

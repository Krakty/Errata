#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Regression test for RenkuOS issue #1476: mounting a packagefs volume whose
# packages conflict (an entry that is a directory in one package and a
# symlink or a file in another) fails, as it should, but the failed mount
# then panicked the kernel. Volume::_AddInitialPackages() removed the
# content of the packages it had added and left them in the volume's package
# table, and the volume's destructor removed the content of every package in
# the table again, also of those that had never been added:
# "ASSERT FAILED ... DoublyLinkedList.h" or a page fault at 0x40 in
# UnpackingDirectory::RemovePackageNode().
#
# The test makes several sets of conflicting packages, so that the hash table
# order puts the conflict at different places, and mounts each. Every mount
# has to fail, and the system has to survive it. A set without a conflict
# must still mount, show its files and unmount.
#
# usage: failed_mount_cleanup_test.sh [rounds]
# Exit status: 0 passed, 1 failed. Before the fix, the kernel panics.

set -u
rounds=${1:-3}
dir=$(mktemp -d /tmp/pkgfs_failed_mount_test.XXXXXX)
fail=0

make_package() { # set name kind(dir|link|file|plain)
	root="$dir/src/$1/$2"
	mkdir -p "$root/data/pkgfs_mount_test" "$dir/$1"
	case $3 in
		dir)
			mkdir -p "$root/data/pkgfs_mount_test/entry"
			echo "$2" > "$root/data/pkgfs_mount_test/entry/file"
			;;
		link)
			ln -s /tmp "$root/data/pkgfs_mount_test/entry"
			;;
		file)
			echo "$2" > "$root/data/pkgfs_mount_test/entry"
			;;
		plain)
			echo "$2" > "$root/data/pkgfs_mount_test/$2"
			;;
	esac
	cat > "$root/.PackageInfo" <<EOI
name $2
version 1-1
architecture any
summary "packagefs failed mount test package"
description "packagefs failed mount test package"
packager "test"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $2 = 1 }
EOI
	package create -q -C "$root" "$dir/$1/$2-1-1-any.hpkg" || {
		echo "FAIL: cannot create package $2"
		fail=1
	}
}

# The names decide the order in the volume's hash table, so use several.
set_count=0
for names in "pkgtesta pkgtestb" "pkgtestb pkgtesta" "zeta alpha" \
		"alpha zeta" "one two" "two one"; do
	set -- $names
	for kind in link file; do
		set_count=$((set_count + 1))
		make_package "conflict$set_count" "$1" dir
		make_package "conflict$set_count" "$2" $kind
		# packages that come before and after the conflicting ones
		make_package "conflict$set_count" "aaa$set_count" plain
		make_package "conflict$set_count" "mmm$set_count" plain
		make_package "conflict$set_count" "zzz$set_count" plain
	done
done
make_package good gooddir dir
make_package good goodplain plain

mkdir -p "$dir/mnt"
sync

round=1
while [ $round -le $rounds ]; do
	i=1
	while [ $i -le $set_count ]; do
		if mount -t packagefs -p "packages=$dir/conflict$i" "$dir/mnt" \
				2> "$dir/mount.err"; then
			echo "FAIL round $round: conflicting set $i was mounted"
			ls -lR "$dir/mnt"
			unmount "$dir/mnt"
			fail=1
		fi
		i=$((i + 1))
	done

	if mount -t packagefs -p "packages=$dir/good" "$dir/mnt"; then
		if [ "$(cat "$dir/mnt/data/pkgfs_mount_test/entry/file")" != gooddir ] \
			|| [ ! -f "$dir/mnt/data/pkgfs_mount_test/goodplain" ]; then
			echo "FAIL round $round: the good set does not show its files"
			fail=1
		fi
		unmount "$dir/mnt" || {
			echo "FAIL round $round: cannot unmount the good set"
			fail=1
		}
	else
		echo "FAIL round $round: the set without a conflict did not mount"
		fail=1
	fi

	echo "round $round: $set_count conflicting sets refused"
	sync
	round=$((round + 1))
done

rm -rf "$dir"
if [ $fail -eq 0 ]; then
	echo "failed_mount_cleanup_test: PASSED"
else
	echo "failed_mount_cleanup_test: FAILED"
fi
exit $fail

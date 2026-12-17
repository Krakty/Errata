#!/bin/sh
# Regression test for #20067 and #19766: when packagefs fails to add a node of
# a package that is being activated (here: an entry that is a file in the new
# package and a directory in an active one), it rolls the package back. The
# rollback removed the nodes that were completely added, but not the
# ancestor directories of the failed node, which are added first. Those
# directories kept package nodes of the package that is then deleted, and
# later changes to them used freed memory: "ASSERT FAILED ...
# DoublyLinkedList.h" in UnpackingDirectory::RemovePackageNode() on the next
# upgrade (#20067), or a general protection fault in
# UnpackingNode::NodeInitVFS() when looking the directory up (#19766).
#
# Runs on a live system: it installs and removes test packages in ~/config
# (the home packagefs), so the system packages are not touched.
# Before the fix the stale package node keeps the test directory alive after
# its only real package is removed (and the system may enter KDL); with the
# fix the directory disappears with that package.

set -u
dir=$(mktemp -d /tmp/pkgfs_rollback_test.XXXXXX)
packages=$(finddir B_USER_PACKAGES_DIRECTORY)
data=$(finddir B_USER_DATA_DIRECTORY)
testdir="$data/pkgfs_rollback_test"
fail=0

make_package() { # name kind(dir|file)
	mkdir -p "$dir/$1/data/pkgfs_rollback_test"
	if [ "$2" = dir ]; then
		mkdir -p "$dir/$1/data/pkgfs_rollback_test/entry"
		echo "$1" > "$dir/$1/data/pkgfs_rollback_test/entry/file"
	else
		echo "$1" > "$dir/$1/data/pkgfs_rollback_test/entry"
	fi
	cat > "$dir/$1.info" <<EOF
name $1
version 1-1
architecture any
summary "packagefs rollback test package"
description "packagefs rollback test package"
packager "test"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $1 = 1 }
EOF
	(cd "$dir/$1" && package create -q -i "$dir/$1.info" \
		"$dir/$1-1-1-any.hpkg")
}

make_package pkgfsrollbackdir dir
make_package pkgfsrollbackfile file

for round in 1 2 3; do
	pkgman install -y -H "$dir/pkgfsrollbackdir-1-1-any.hpkg" > /dev/null 2>&1
	if [ ! -d "$testdir/entry" ]; then
		echo "FAIL round $round: directory package not activated"
		fail=1
		break
	fi
	# must fail: "entry" is a file here and a directory in the active package
	pkgman install -y -H "$dir/pkgfsrollbackfile-1-1-any.hpkg" \
		> /dev/null 2>&1
	if [ -f "$testdir/entry" ]; then
		echo "FAIL round $round: conflicting package activated"
		fail=1
	fi
	ls -laR "$testdir" > /dev/null 2>&1
	pkgman uninstall -y -H pkgfsrollbackdir > /dev/null 2>&1
	if [ -e "$testdir" ]; then
		echo "FAIL round $round: $testdir still exists after removing its" \
			"only package (stale package node from the failed activation)"
		ls -la "$testdir" 2>&1
		fail=1
		break
	fi
	echo "round $round: ok"
done

pkgman uninstall -y -H pkgfsrollbackdir pkgfsrollbackfile > /dev/null 2>&1
rm -f "$packages/pkgfsrollbackdir-1-1-any.hpkg" \
	"$packages/pkgfsrollbackfile-1-1-any.hpkg"
rm -rf "$dir"

if [ $fail -eq 0 ]; then
	echo "PASS"
fi
exit $fail

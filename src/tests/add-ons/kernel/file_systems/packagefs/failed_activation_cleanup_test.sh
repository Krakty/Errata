#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Regression test for #20067, #19766 and the panic of #19767: when packagefs
# fails to add a node of a package that is being activated, it rolls the
# package back. The rollback removed the nodes that were completely added,
# but not the ancestor directories of the failed node, which are added
# first. Those directories kept package nodes of the package that is then
# deleted, and later changes to them used freed memory: "ASSERT FAILED ...
# DoublyLinkedList.h" in UnpackingDirectory::RemovePackageNode() on the next
# upgrade (#20067), or a general protection fault (0xdeadbeef pointers) in
# UnpackingDirectory::RemovePackageNode() / UnpackingNode::NodeInitVFS()
# (#19766, #19767).
#
# Two conflicts make the activation fail:
#  - "file": an entry that is a directory in the active package and a file
#    in the new one ("Not a directory"), then the active package is removed;
#  - "symlink": an entry that is a symlink in the active package (like
#    develop/headers/KHR -> os/KHR in mesa_devel) and a directory in the new
#    one (like KHR in libglvnd_devel, #19767: "Is a directory"), then the
#    active package is upgraded (one transaction activating and deactivating
#    a package, where the KDL of #19767 happened) and removed.
#
# Runs on a live system: it installs and removes test packages in ~/config
# (the home packagefs), so the system packages are not touched.
# Before the fix the stale package node keeps the test directory alive after
# its only real package is removed (and the system may enter KDL); with the
# fix the directory disappears with that package.

# Usage: failed_activation_cleanup_test.sh [file] [symlink] (default: both)

set -u
cases=${*:-file symlink}
dir=$(mktemp -d /tmp/pkgfs_rollback_test.XXXXXX)
packages=$(finddir B_USER_PACKAGES_DIRECTORY)
data=$(finddir B_USER_DATA_DIRECTORY)
testdir="$data/pkgfs_rollback_test"
fail=0

make_package() { # name version kind(dir|file|symlink)
	local root="$dir/$1-$2/data/pkgfs_rollback_test"
	mkdir -p "$root"
	case "$3" in
	dir)
		mkdir -p "$root/entry"
		echo "$1" > "$root/entry/file"
		;;
	file)
		echo "$1" > "$root/entry"
		;;
	symlink)
		mkdir -p "$root/os/entry"
		echo "$1" > "$root/os/entry/file"
		ln -s os/entry "$root/entry"
		;;
	esac
	cat > "$dir/$1-$2.info" <<EOF
name $1
version $2-1
architecture any
summary "packagefs rollback test package"
description "packagefs rollback test package"
packager "test"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $1 = $2 }
EOF
	(cd "$dir/$1-$2" && package create -q -i "$dir/$1-$2.info" \
		"$dir/$1-$2-1-any.hpkg")
}

check_gone() { # case round
	if [ -e "$testdir" ]; then
		echo "FAIL $1 round $2: $testdir still exists after removing its" \
			"only package (stale package node from the failed activation)"
		ls -la "$testdir" 2>&1
		fail=1
		return 1
	fi
	return 0
}

make_package pkgfsrollbackdir 1 dir
make_package pkgfsrollbackfile 1 file
make_package pkgfsrollbacklink 1 symlink
make_package pkgfsrollbacklink 2 symlink

# case "file": directory active, conflicting file package added
case " $cases " in *" file "*) rounds="1 2 3" ;; *) rounds="" ;; esac
for round in $rounds; do
	pkgman install -y -H "$dir/pkgfsrollbackdir-1-1-any.hpkg" > /dev/null 2>&1
	if [ ! -d "$testdir/entry" ]; then
		echo "FAIL file round $round: directory package not activated"
		fail=1
		break
	fi
	# must fail: "entry" is a file here and a directory in the active package
	pkgman install -y -H "$dir/pkgfsrollbackfile-1-1-any.hpkg" \
		> /dev/null 2>&1
	if [ -f "$testdir/entry" ]; then
		echo "FAIL file round $round: conflicting package activated"
		fail=1
	fi
	ls -laR "$testdir" > /dev/null 2>&1
	pkgman uninstall -y -H pkgfsrollbackdir > /dev/null 2>&1
	check_gone file $round || break
	echo "file round $round: ok"
done
pkgman uninstall -y -H pkgfsrollbackdir pkgfsrollbackfile > /dev/null 2>&1

# case "symlink" (#19767): symlink active, conflicting directory package
# added, then the symlink package is upgraded and removed
case " $cases " in *" symlink "*) rounds="1 2 3" ;; *) rounds="" ;; esac
if [ $fail -eq 0 ]; then
	for round in $rounds; do
		pkgman install -y -H "$dir/pkgfsrollbacklink-1-1-any.hpkg" \
			> /dev/null 2>&1
		if [ ! -L "$testdir/entry" ]; then
			echo "FAIL symlink round $round: symlink package not activated"
			fail=1
			break
		fi
		# must fail: "entry" is a directory here and a symlink in the
		# active package
		pkgman install -y -H "$dir/pkgfsrollbackdir-1-1-any.hpkg" \
			> /dev/null 2>&1
		if [ -d "$testdir/entry/file" ] || [ ! -L "$testdir/entry" ]; then
			echo "FAIL symlink round $round: conflicting package activated"
			fail=1
		fi
		ls -laR "$testdir" > /dev/null 2>&1
		# the next transaction: activate 1, deactivate 1 (the #19767 KDL)
		pkgman install -y -H "$dir/pkgfsrollbacklink-2-1-any.hpkg" \
			> /dev/null 2>&1
		if [ ! -L "$testdir/entry" ]; then
			echo "FAIL symlink round $round: upgraded symlink package not" \
				"activated"
			fail=1
		fi
		ls -laR "$testdir" > /dev/null 2>&1
		pkgman uninstall -y -H pkgfsrollbacklink > /dev/null 2>&1
		check_gone symlink $round || break
		echo "symlink round $round: ok"
	done
fi

pkgman uninstall -y -H pkgfsrollbackdir pkgfsrollbackfile pkgfsrollbacklink \
	> /dev/null 2>&1
rm -f "$packages"/pkgfsrollback*-any.hpkg
rm -rf "$dir"

if [ $fail -eq 0 ]; then
	echo "PASS"
fi
exit $fail

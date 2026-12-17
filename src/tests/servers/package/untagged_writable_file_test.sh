#!/bin/sh
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# HaikuPorts issue #12890: a global writable file (settings/...) that has no
# SYS:PACKAGE attribute was never updated by package_daemon again, and every
# update of its package warned
#   "... cannot be updated automatically, since it doesn't have a SYS:PACKAGE
#    attribute. Please perform the update manually if needed."
# The files of the packages in an image are extracted by build_haiku_image,
# which does not set the attribute, so this happened for fontconfig's
# fonts.conf, git's gitconfig and the other default settings of a fresh
# install.
#
# This test installs a small package with a global writable file into the home
# volume, removes the attribute from the installed file and updates the
# package:
#	1. to a revision with the same file: the file must be tagged with the new
#	   package and no warning given,
#	2. (attribute removed again) to a revision with a changed file: the
#	   unchanged old file must be replaced by the new one, without a warning,
#	3. (attribute removed again, file edited by the user) to another revision:
#	   the user's file must be kept and the warning given.
#
# Usage: untagged_writable_file_test.sh [package_daemon path]
# Without a path the running package_daemon is used. With one, the system
# package_daemon is stopped, that binary is started instead, and the system
# one is started again at the end. Must be run as root.

daemon=$1
work=/boot/home/untagged_writable_file_test
name=untagged_wf_test
target=/boot/home/config/settings/$name.conf
failures=0

check()
{
	if [ "$1" = 0 ]; then
		echo "$2: ok"
	else
		echo "$2: FAILED"
		failures=$((failures + 1))
	fi
}

build()
{
	# build <revision> <content>
	dir=$work/src-$1
	rm -rf "$dir"
	mkdir -p "$dir/settings"
	echo "$2" > "$dir/settings/$name.conf"
	cat > "$dir/.PackageInfo" <<EOF
name $name
version 1-$1
architecture any
summary "untagged writable file test"
description "Used by untagged_writable_file_test.sh."
packager "test <test@localhost>"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $name = 1-$1 }
global-writable-files { "settings/$name.conf" auto-merge }
EOF
	rm -f "$work/$name-1-$1-any.hpkg"
	package create -q -C "$dir" "$work/$name-1-$1-any.hpkg"
}

install()
{
	pkgman install -y -H "$work/$name-1-$1-any.hpkg" > "$work/install-$1.log" 2>&1
	cat "$work/install-$1.log" | grep -i -e warning -e error
}

attribute()
{
	catattr -d SYS:PACKAGE "$target" 2>/dev/null
}

restore_daemon()
{
	if [ -n "$daemon" ]; then
		kill $daemonPid 2>/dev/null
		sleep 1
		launch_roster start x-vnd.haiku-package_daemon
		sleep 2
	fi
}

rm -rf "$work"
mkdir -p "$work"
pkgman uninstall -y -H $name > /dev/null 2>&1
rm -f "$target"

if [ -n "$daemon" ]; then
	launch_roster stop x-vnd.haiku-package_daemon
	sleep 2
	"$daemon" > "$work/daemon.log" 2>&1 &
	daemonPid=$!
	sleep 3
fi

build 1 "original"
build 2 "original"
build 3 "changed"
build 4 "changed again"

install 1 > /dev/null
[ "$(cat $target 2>/dev/null)" = original ] && [ "$(attribute)" = "$name-1-1" ]
check $? "installed file tagged by package_daemon"

# 1. same content, no attribute
rmattr SYS:PACKAGE "$target" 2>/dev/null
out=$(install 2)
echo "$out" | grep -q SYS:PACKAGE
[ $? != 0 ]; check $? "same file: no SYS:PACKAGE warning"
[ "$(attribute)" = "$name-1-2" ]
check $? "same file: tagged with the new package ($(attribute))"

# 2. changed content in the new package, untouched file without attribute
rmattr SYS:PACKAGE "$target" 2>/dev/null
out=$(install 3)
echo "$out" | grep -q SYS:PACKAGE
[ $? != 0 ]; check $? "changed file: no SYS:PACKAGE warning"
[ "$(cat $target)" = changed ]
check $? "changed file: updated to the new version ($(cat $target))"
[ "$(attribute)" = "$name-1-3" ]
check $? "changed file: tagged with the new package ($(attribute))"

# 3. file edited by the user and without attribute: keep it, warn
rmattr SYS:PACKAGE "$target" 2>/dev/null
echo "user edit" > "$target"
out=$(install 4)
echo "$out" | grep -q SYS:PACKAGE
check $? "user-edited file: SYS:PACKAGE warning still given"
[ "$(cat $target)" = "user edit" ]
check $? "user-edited file: kept"

pkgman uninstall -y -H $name > /dev/null 2>&1
rm -f "$target"
restore_daemon

if [ $failures = 0 ]; then
	echo PASS
	exit 0
fi
echo "FAIL ($failures)"
exit 1

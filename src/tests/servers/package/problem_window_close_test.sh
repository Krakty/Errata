#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Regression test for #16681: closing the "Package problems" window while
# package_daemon (or SoftwareUpdater) waits for an answer crashed the waiting
# thread in ProblemWindow::Go(): QuitRequested() let the window quit and Go()
# then called Hide() on the deleted window.
#
# Runs on a live system with a desktop. It activates a package with a missing
# dependency in ~/config/packages, waits for package_daemon's problem window,
# closes it the way the close button does (B_QUIT_REQUESTED), and checks that
# package_daemon survives and shows the window again for the next problem.
# The test packages are removed afterwards.
#
# Using the deleted window does not crash every time (it is a use after
# free), so the window is closed in five rounds.

set -u
dir=$(mktemp -d /tmp/problem_window_test.XXXXXX)
packages=$(finddir B_USER_PACKAGES_DIRECTORY)
fail=0

daemon_team() {
	# the team id is the fourth column from the end ("ps" prints arguments)
	ps | grep -v grep | grep "/package_daemon" | awk '{ print $(NF - 3) }'
}

make_package() {
	mkdir -p "$dir/$1/data"
	echo "$1" > "$dir/$1/data/$1.txt"
	cat > "$dir/$1/.PackageInfo" <<EOF
name $1
version 1.0-1
architecture any
summary "problem window test package"
description "Requires a package that does not exist."
packager "test <test@example.org>"
vendor "test"
licenses { "MIT" }
copyrights { "2026 test" }
provides { $1 = 1.0-1 }
requires { problem_window_test_missing_dependency >= 2 }
EOF
	package create -q -C "$dir/$1" "$dir/$1-1.0-1-any.hpkg"
}

wait_for_window() {
	for i in $(seq 30); do
		if hey package_daemon get Title of Window 0 2>/dev/null \
				| grep -q "Package problems" \
			&& hey package_daemon get Hidden of Window 0 2>/dev/null \
				| grep -qi "false"; then
			return 0
		fi
		sleep 1
	done
	return 1
}

cleanup() {
	hey package_daemon _CNC of Window 0 >/dev/null 2>&1
	rm -f "$packages"/problemwindowtest*-1.0-1-any.hpkg
	rm -rf "$dir"
}
trap cleanup EXIT

team=$(daemon_team)
if [ -z "$team" ]; then
	echo "FAIL: package_daemon is not running"
	exit 1
fi
echo "package_daemon team $team"

for round in 1 2 3 4 5; do
	package=problemwindowtest$round
	make_package $package
	cp "$dir/$package-1.0-1-any.hpkg" "$packages/"
	if ! wait_for_window; then
		echo "FAIL: round $round: no visible problem window"
		fail=1
		break
	fi

	# what the window's close button sends
	hey package_daemon quit Window 0 >/dev/null 2>&1
	sleep 3
	rm -f "$packages/$package-1.0-1-any.hpkg"
	sleep 1

	if [ "$(daemon_team)" != "$team" ]; then
		echo "FAIL: round $round: package_daemon died after the problem" \
			"window was closed (team $team, now $(daemon_team))"
		fail=1
		break
	fi
	echo "ok: round $round: package_daemon survived closing the window"
done

if [ $fail -ne 0 ]; then
	echo "FAIL"
	exit 1
fi
echo "PASS"

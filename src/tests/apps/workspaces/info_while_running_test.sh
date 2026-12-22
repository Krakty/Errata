#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #20147: "Workspaces -i" printed nothing (and still exited with 0)
# when Workspaces was already running.
#
# Usage: info_while_running_test.sh [<Workspaces>]
# Passes if -i prints the layout both without and with a running instance.

workspaces=${1:-/boot/system/apps/Workspaces}
status=0

check()
{
	output=$(timeout 10 "$workspaces" -i)
	echo "$1: \"$output\""
	case "$output" in
		"layout (columns,rows): "[0-9]*x[0-9]*)
			;;
		*)
			echo "FAIL: no layout printed $1"
			status=1
			;;
	esac
}

check "without a running instance"

"$workspaces" > /dev/null 2>&1 &
team=$!
sleep 3
check "with a running instance"
kill $team

if [ $status -eq 0 ]; then
	echo PASS
fi
exit $status

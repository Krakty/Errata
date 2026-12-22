#!/bin/bash
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# When debug_server killed a crashed team (action "kill", after a core file
# or a report it wrote itself), the kernel's B_DEBUGGER_MESSAGE_TEAM_DELETED
# for the team could arrive after the team's handler was gone. debug_server
# then made a new handler for the dead team, which failed to get its info
# and killed it again:
#   debug_server: TeamDebugHandler::Init(): Failed to get info for team <n>
#   debug_server: KillTeam(): Error getting info for team <n>: ...invalid team
#   debug_server: Killing team <n> ()
#
# Crashes teams on the paths that end with debug_server killing them and
# checks that the syslog has none of these lines for them, and that each
# team was killed exactly once.
#
# Run on a test guest, as the desktop user, with crashing_app
# (src/tests/servers/debug) in the current directory. When
# gui_server_crash_restart_test (same directory) is there as well, the
# input_server crash path is tested too (the input_server is restarted).
# The debug_server settings file is replaced during the test and restored
# afterwards.

settingsDir=/boot/home/config/settings/system/debug_server
settings=$settingsDir/settings
syslog=/var/log/syslog
failures=0

new_lines() {
	# new_lines <first line> : debug_server lines of the syslog from there
	tail -n +"$1" "$syslog" | grep "debug_server:"
}

wait_for_kill() {
	# wait_for_kill <first line> <team>
	for _ in $(seq 50); do
		new_lines "$1" | grep -q "Killing team $2 " && return 0
		sleep 0.2
	done
	return 1
}

check() {
	# check <case> <first line> <team>
	local name=$1 first=$2 team=$3
	if ! wait_for_kill "$first" "$team"; then
		echo "FAIL $name: debug_server did not kill team $team"
		failures=$((failures + 1))
		return
	fi
	# the TEAM_DELETED message follows the kill; give it time to arrive
	sleep 3
	local bad kills
	bad=$(new_lines "$first" | grep -e "Failed to get info for team $team:" \
		-e "Error getting info for team $team:")
	kills=$(new_lines "$first" | grep -c "Killing team $team ")
	if [ -n "$bad" ] || [ "$kills" != 1 ]; then
		echo "FAIL $name: team $team, $kills kill(s)"
		echo "$bad" | sed 's/^/      /'
		failures=$((failures + 1))
	else
		echo "ok   $name: team $team killed once, never queried after"
	fi
}

crash_app() {
	# crash_app <action> <crashing_app arguments...>
	local action=$1
	shift
	echo "default_action $action" > "$settings"
	local first=$(($(wc -l < "$syslog") + 1))
	./crashing_app "$@" > /dev/null 2>&1 &
	local team=$!
	wait $team 2> /dev/null
	check "action $action, crashing_app $*" "$first" "$team"
}

if [ ! -x ./crashing_app ]; then
	echo "crashing_app must be in the current directory" >&2
	exit 2
fi

mkdir -p "$settingsDir"
saved=
if [ -f "$settings" ]; then
	saved=$(mktemp)
	cp "$settings" "$saved"
fi

crash_app kill segv
crash_app kill --multi segv
crash_app kill --thread segv
crash_app core segv
rm -f /boot/home/Desktop/core-crashing_app-*

if [ -x ./gui_server_crash_restart_test ]; then
	# a crashed GUI server: debug_server writes the report and kills it
	rm -f "$settings"
	first=$(($(wc -l < "$syslog") + 1))
	output=$(./gui_server_crash_restart_test input_server 2>&1)
	team=$(echo "$output" | sed -n 's/^input_server (team \([0-9]*\)).*/\1/p')
	if [ -z "$team" ]; then
		echo "FAIL input_server crash: $output"
		failures=$((failures + 1))
	else
		check "crashed input_server (report)" "$first" "$team"
	fi
	rm -f /boot/home/Desktop/input_server-*-debug-*.report
fi

if [ -n "$saved" ]; then
	cp "$saved" "$settings"
	rm -f "$saved"
else
	rm -f "$settings"
fi

echo "$failures failure(s)"
[ $failures = 0 ]

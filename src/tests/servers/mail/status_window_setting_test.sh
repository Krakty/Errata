#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #7254: changing "Show status window" in the E-mail preferences
# did not reach accounts the mail_daemon already runs; only a restart of the
# daemon (or a change to the accounts) made it take effect.
#
# Needs pop3_test_server.py (src/tests/add-ons/mail) serving a spool of a few
# dozen messages at <server> <port> (from a QEMU guest, the host is 10.0.2.2),
# and mail_test_tool built for the guest in the current directory. Every round
# empties the local folder, so the same server messages are fetched again.
#
# Usage: status_window_setting_test.sh <server> <port>
server=${1:-10.0.2.2}
port=${2:-1110}
name=pop7254
dest=/boot/home/mail/$name
tool=./mail_test_tool
failures=0

notification_shown() {
	hey notification_server get Hidden of Window 0 2>/dev/null \
		| grep -q "B_BOOL_TYPE) : FALSE"
}

wait_hidden() {
	for _ in $(seq 30); do
		notification_shown || return 0
		sleep 1
	done
}

# Fetches all messages again and reports whether a status notification showed
# up while doing so.
fetch() {
	wait_hidden
	rm -rf "$dest"
	$tool check $name > /dev/null
	for _ in $(seq 20); do
		sleep 0.25
		notification_shown && return 0
	done
	return 1
}

expect() {
	local what=$1 want=$2 got=hidden
	fetch && got=shown
	if [ "$got" = "$want" ]; then
		echo "ok   $what: status $got"
	else
		echo "FAIL $what: status $got, expected $want"
		failures=$((failures + 1))
	fi
}

$tool quit > /dev/null 2>&1
sleep 2
$tool remove $name > /dev/null
$tool settings statuswindow=0 > /dev/null
$tool account $name POP3 "$server" "$port" "$dest" > /dev/null || exit 2
sleep 1

expect "\"never\" at daemon start" hidden
$tool settings statuswindow=3 > /dev/null
sleep 1
expect "changed to \"always\" while running" shown
$tool settings statuswindow=0 > /dev/null
sleep 1
expect "changed back to \"never\" while running" hidden

$tool quit > /dev/null
$tool remove $name > /dev/null
rm -rf "$dest"
echo "$failures failure(s)"
[ $failures -eq 0 ]

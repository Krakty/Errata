#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #16423: checking mail overwrote a custom MAIL:status ("Later")
# of an IMAP message with "Read", and a message marked unread locally went
# back to "Read" on the second check.
#
# Needs imap_test_server.py (in this directory), started with "--messages 3 --seen 1,2", reachable
# at <server> <port> (from a QEMU guest, the host is 10.0.2.2), and
# imap_test_tool built for the guest in the current directory.
#
# Usage: imap_custom_status_test.sh <server> <port>
server=${1:-10.0.2.2}
port=${2:-1143}
name=imaptest16423
dest=/boot/home/mail/$name
tool=./imap_test_tool
wait_check=12
failures=0

status_of() {
	catattr -d MAIL:status "$1" 2>/dev/null
}

file_for_uid() {
	for f in "$dest"/Inbox/*; do
		[ "$(catattr -d MAIL:unique_id "$f" 2>/dev/null)" = "$1" ] \
			&& { echo "$f"; return; }
	done
}

check_mail() {
	$tool check > /dev/null
	sleep $wait_check
}

expect() {
	local what=$1 file=$2 want=$3
	local got
	got=$(status_of "$file")
	if [ "$got" = "$want" ]; then
		echo "ok   $what: MAIL:status is \"$got\""
	else
		echo "FAIL $what: MAIL:status is \"$got\", expected \"$want\""
		failures=$((failures + 1))
	fi
}

$tool quit > /dev/null 2>&1
sleep 2
$tool remove $name > /dev/null
rm -rf "$dest"
$tool account $name "$server" "$port" "$dest" || exit 2
check_mail

later=$(file_for_uid 1)
unread=$(file_for_uid 2)
if [ -z "$later" ] || [ -z "$unread" ]; then
	echo "FAIL: messages were not fetched"; ls -la "$dest" "$dest"/* 2>&1
	exit 1
fi
expect "fetched, seen on the server" "$later" Read

# What Mail's "Close and / Set to... / Later" does.
addattr -t string MAIL:status Later "$later"
# What Mail's "Mark as unread" does.
addattr -t string MAIL:status New "$unread"
addattr -t int32 MAIL:read 0 "$unread"

for round in 1 2 3; do
	check_mail
	expect "custom status, check $round" "$later" Later
	expect "marked unread, check $round" "$unread" New
done

# Again with a fresh mail_daemon, which reads the flags back from disk.
$tool quit > /dev/null
sleep 3
for round in 1 2; do
	check_mail
	expect "custom status, restarted daemon, check $round" "$later" Later
	expect "marked unread, restarted daemon, check $round" "$unread" New
done

$tool quit > /dev/null
$tool remove $name > /dev/null
echo "$failures failure(s)"
[ $failures -eq 0 ]

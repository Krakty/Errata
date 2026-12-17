#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #12599: with the mail folder on a volume mounted read-only,
# the mail_daemon kept fetching from the server and failed silently: the
# POP3 add-on downloaded a message and could not store it, the IMAP add-on
# could not create its folders; neither told the user.
#
# Needs pop3_test_server.py (a spool with some mail) at <server> <pop port>
# and imap_test_server.py or imap_spool_server.py at <server> <imap port>
# (from a QEMU guest, the host is 10.0.2.2), and mail_test_tool (this
# directory) built for the guest in the current directory. The test makes a
# BFS image, mounts it read-only on /mailro_test, and restarts the
# mail_daemon; it reads the daemon's error log window with hey.
#
# Usage: read_only_destination_test.sh <server> <pop port> <imap port>
server=${1:-10.0.2.2}
pop_port=$2
imap_port=$3
tool=./mail_test_tool
image=/boot/home/t/mailro_test_$$.img
mountpoint=/mailro_test
failures=0

errors() {
	local count
	count=$(hey mail_daemon count View of View 1 of View 0 of Window 0 \
		2>/dev/null | sed -n 's/.*(B_INT32_TYPE) : \([0-9]*\).*/\1/p')
	for i in $(seq 0 $((${count:-0} - 1))); do
		hey mail_daemon get Text [0 to 1000] of View 0 of View $i \
			of View 1 of View 0 of Window 0 2>/dev/null | tr '\n' ' ' \
			| sed -n 's/.*(B_STRING_TYPE) : "\(.*\)" *"error".*/\1/p'
		echo
	done
}

expect_error() {
	local name=$1 dir=$2
	local text
	text=$(errors | grep "^$name ")
	echo "     $name: ${text:-(no message)}"
	if echo "$text" | grep -q "Cannot store mail in $dir"; then
		echo "ok   $name reports the read-only destination"
	else
		echo "FAIL $name: no error about $dir"
		failures=$((failures + 1))
	fi
}

release() {
	# Tracker looks at a new volume for a moment; retry until it lets go.
	for _ in $(seq 10); do
		df $mountpoint 2> /dev/null | grep -q mailro_test || return 0
		unmount $mountpoint 2> /dev/null && return 0
		sleep 1
	done
}

$tool quit > /dev/null 2>&1
sleep 2
release
rm -f "$image"
dd if=/dev/zero of="$image" bs=1M count=16 2> /dev/null
mkfs -q -t bfs "$image" mailro_test > /dev/null \
	|| { echo "setup failed"; exit 2; }
mkdir -p $mountpoint
mount "$image" $mountpoint || { echo "setup failed"; exit 2; }
mkdir -p $mountpoint/pop $mountpoint/imap
release
mount -ro "$image" $mountpoint || { echo "setup failed"; exit 2; }

nohup /system/servers/mail_daemon > /dev/null 2>&1 < /dev/null &
sleep 3
$tool account rotest_pop POP3 "$server" "$pop_port" $mountpoint/pop \
	> /dev/null
sleep 1.1
$tool account rotest_imap IMAP "$server" "$imap_port" $mountpoint/imap \
	> /dev/null
sleep 3
$tool check > /dev/null
sleep 10

expect_error rotest_pop $mountpoint/pop
expect_error rotest_imap $mountpoint/imap

$tool remove rotest_pop > /dev/null
$tool remove rotest_imap > /dev/null
$tool quit > /dev/null
sleep 2
release
rm -f "$image"
echo "$failures failure(s)"
[ $failures -eq 0 ]

#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku tickets #16905, #13229 and #16493: once one mail check failed because
# the IMAP server could not be reached (network down, not up yet, server
# restarting), the mail_daemon never fetched new mail again until it was
# restarted. The worker that replaced the failed one only listed the folders;
# the known folders were never given to it.
#
# Needs imap_spool_server.py (in this directory) started with
# "--spool DIR --control CPORT" on a spool that has an INBOX folder,
# reachable at <server> <port> (from a QEMU guest, the host is 10.0.2.2),
# and mail_test_tool (src/tests/add-ons/mail) built for the guest in the
# current directory. The mail_daemon must already be running, with no other
# account enabled (the test checks all accounts).
#
# Usage: imap_reconnect_test.sh <server> <port> <control port>
server=${1:-10.0.2.2}
port=${2:-1143}
cport=${3:-1144}
name=imaptest16905
dest=/boot/home/mail/$name
tool=./mail_test_tool
wait_check=8
failures=0

control() {
	python3 -c 'import socket, sys
s = socket.create_connection((sys.argv[1], int(sys.argv[2])))
s.sendall((sys.argv[3] + "\n").encode())
print(s.makefile().readline().strip())' "$server" "$cport" "$*"
}

count() {
	ls "$dest"/Inbox 2>/dev/null | wc -l
}

check_mail() {
	$tool check > /dev/null
	sleep $wait_check
}

expect_count() {
	local what=$1 want=$2
	local got
	got=$(count)
	if [ "$got" -eq "$want" ]; then
		echo "ok   $what: $got message(s) in Inbox"
	else
		echo "FAIL $what: $got message(s) in Inbox, expected $want"
		failures=$((failures + 1))
	fi
}

$tool remove $name > /dev/null
rm -rf "$dest"
control online > /dev/null
$tool account $name IMAP "$server" "$port" "$dest" > /dev/null || exit 2
sleep 4
check_mail
before=$(count)
echo "first check: $before message(s)"
[ "$before" -gt 0 ] || { echo "FAIL: nothing fetched"; exit 1; }

control deliver INBOX > /dev/null
check_mail
expect_count "new mail, server reachable" $((before + 1))

# The server goes away for one check; the add-on retries for about ten
# seconds, then gives up on this check.
control offline > /dev/null
$tool check > /dev/null
sleep 16
control online > /dev/null

control deliver INBOX > /dev/null
for round in 1 2; do
	check_mail
	expect_count "new mail after the server came back, check $round" \
		$((before + 2))
done

$tool remove $name > /dev/null
echo "$failures failure(s)"
[ $failures -eq 0 ]

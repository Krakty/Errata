#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #14441: when the POP3 server closed the connection, the
# mail_daemon's POP3 thread spun at full CPU, printing "SendCommand Bug! Had
# to flush 0 bytes" forever: the closed socket is always readable, and the
# flush loop took the 0-byte read for data.
#
# Needs pop3_test_server.py (in this directory) started with
# "--spool DIR --close-after UIDL:1000" (it answers UIDL, then closes the
# connection) at <server> <port> (from a QEMU guest, the host is 10.0.2.2),
# and mail_test_tool built for the guest in the current directory. The test
# restarts the mail_daemon to capture its output.
#
# Usage: pop3_closed_connection_test.sh <server> <port>
server=${1:-10.0.2.2}
port=${2:-1110}
name=pop3test14441
dest=/boot/home/mail/$name
tool=./mail_test_tool
log=/boot/home/t/pop3_closed_connection.log
failures=0

$tool quit > /dev/null 2>&1
sleep 2
$tool remove $name > /dev/null
rm -rf "$dest"
$tool account $name POP3 "$server" "$port" "$dest" > /dev/null || exit 2
nohup /system/servers/mail_daemon > "$log" 2>&1 < /dev/null &
sleep 3
$tool check > /dev/null
sleep 10

# A daemon whose POP3 thread spins does not quit.
$tool quit > /dev/null
for _ in $(seq 10); do
	pidof mail_daemon > /dev/null || break
	sleep 1
done
if pidof mail_daemon > /dev/null; then
	echo "FAIL: the mail_daemon does not quit"
	failures=$((failures + 1))
	kill -9 $(pidof mail_daemon)
	sleep 1
else
	echo "ok   the mail_daemon quit"
fi

size=$(stat -c %s "$log")
flushes=$(grep -c "Had to flush 0 bytes" "$log")
echo "daemon output: $size bytes, $flushes empty flushes"
grep -m 3 "POP3" "$log"
if [ "$flushes" -gt 0 ] || [ "$size" -gt 100000 ]; then
	echo "FAIL: the POP3 thread loops on the closed connection"
	failures=$((failures + 1))
else
	echo "ok   the closed connection ended the check"
fi

$tool remove $name > /dev/null
rm -rf "$dest" "$log"
echo "$failures failure(s)"
[ $failures -eq 0 ]

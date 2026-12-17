#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #20471 (and #18579): every failure to set up the connection
# to the SMTP server was reported as "General system error", whatever the
# reason: a refused connection, a certificate that could not be verified, a
# server that does not speak TLS on that port. Each also came with a second,
# equally vague "Could not connect" message.
#
# Needs, at <server> (from a QEMU guest, the host is 10.0.2.2):
#   <tls port>       smtp_test_server.py --tls CERT KEY, with a certificate
#                    the guest does not trust (a self-signed test one)
#   <plain port>     smtp_test_server.py --starttls CERT KEY (any plain-text
#                    SMTP server does)
#   <closed port>    nothing listening
# and mail_test_tool (this directory) built for the guest in the current
# directory. The test restarts the mail_daemon, and reads its error log
# window with hey.
#
# Usage: smtp_connect_error_test.sh <server> <tls port> <plain port>
#		<closed port>
server=${1:-10.0.2.2}
tls_port=$2
plain_port=$3
closed_port=$4
tool=./mail_test_tool
failures=0

errors() {
	local count
	count=$(hey mail_daemon count View of View 1 of View 0 of Window 0 \
		2>/dev/null | sed -n 's/.*(B_INT32_TYPE) : \([0-9]*\).*/\1/p')
	for i in $(seq 0 $((${count:-0} - 1))); do
		hey mail_daemon get Text [0 to 1000] of View 0 of View $i \
			of View 1 of View 0 of Window 0 2>/dev/null \
			| sed -n 's/.*(B_STRING_TYPE) : "\(.*\)"/\1/p'
	done
}

# Sends one message through an account and returns the error messages the
# daemon showed for it.
try_account() {
	local name=$1 port=$2 ssl=$3
	$tool remove $name > /dev/null
	$tool account $name - x 0 /boot/home/mail/x smtp=$server:$port \
		smtpssl=$ssl > /dev/null
	sleep 2
	$tool send $name rcpt@example.invalid "test $name" "body" > /dev/null
	sleep 6
	errors | grep "^$name "
	$tool remove $name > /dev/null
}

expect() {
	local what=$1 text=$2 want=$3
	echo "     $what: ${text:-(no message)}"
	if [ -z "$text" ]; then
		echo "FAIL $what: no error shown"
		failures=$((failures + 1))
	elif echo "$text" | grep -q "General system error"; then
		echo "FAIL $what: the cause is not shown"
		failures=$((failures + 1))
	elif [ -n "$want" ] && ! echo "$text" | grep -qi "$want"; then
		echo "FAIL $what: expected \"$want\""
		failures=$((failures + 1))
	else
		echo "ok   $what"
	fi
}

$tool quit > /dev/null 2>&1
sleep 2
rm -f /boot/home/mail/out/*
nohup /system/servers/mail_daemon > /dev/null 2>&1 < /dev/null &
sleep 3

expect "untrusted certificate" "$(try_account smtperr1 $tls_port 1)" \
	certificate
expect "nothing listening" "$(try_account smtperr2 $closed_port 0)" \
	refused
expect "SSL to a plain-text port" "$(try_account smtperr3 $plain_port 1)" ""

$tool quit > /dev/null
rm -f /boot/home/mail/out/*
echo "$failures failure(s)"
[ $failures -eq 0 ]

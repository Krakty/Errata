#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #18579: the SMTP add-on had no STARTTLS (RFC 3207), so it
# could not send through servers that only offer the submission port 587
# with STARTTLS, as iCloud's smtp.mail.me.com: "SSL" spoke TLS from the
# first byte (port 465 style), "Unencrypted" never upgraded the connection,
# and the server refused AUTH and MAIL before STARTTLS.
#
# Needs, at <server> (from a QEMU guest, the host is 10.0.2.2):
#   <starttls port>  smtp_test_server.py --auth --starttls CERT KEY
#   <plain port>     smtp_test_server.py --auth (no STARTTLS)
# a CA bundle the guest should trust for CERT (passed to the mail_daemon as
# SSL_CERT_FILE), and mail_test_tool (this directory) built for the guest in
# the current directory. The test restarts the mail_daemon.
#
# Usage: smtp_starttls_test.sh <server> <starttls port> <plain port> <bundle>
server=${1:-10.0.2.2}
starttls_port=$2
plain_port=$3
bundle=$4
tool=./mail_test_tool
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

# Sends one message through a new account; prints its MAIL:status and the
# errors shown for the account.
send_through() {
	local name=$1 port=$2 flavor=$3
	$tool remove $name > /dev/null
	$tool account $name - x 0 /boot/home/mail/x smtp=$server:$port \
		smtpauth=1 smtpssl=$flavor > /dev/null
	sleep 2
	$tool send $name rcpt@example.invalid "test $name" "body" > /dev/null
	sleep 6
	for f in /boot/home/mail/out/"test $name "*; do
		echo "status: $(catattr -d MAIL:status "$f" 2>/dev/null)"
	done
	errors | grep "^$name "
	$tool remove $name > /dev/null
}

expect() {
	local what=$1 result=$2 want=$3 text=$4
	echo "$result" | sed 's/^/     /'
	if ! echo "$result" | grep -q "^status: $want"; then
		echo "FAIL $what: expected status $want"
		failures=$((failures + 1))
	elif [ -n "$text" ] && ! echo "$result" | grep -q "$text"; then
		echo "FAIL $what: expected \"$text\""
		failures=$((failures + 1))
	else
		echo "ok   $what"
	fi
}

$tool quit > /dev/null 2>&1
sleep 2
rm -f /boot/home/mail/out/*
SSL_CERT_FILE=$bundle nohup /system/servers/mail_daemon > /dev/null 2>&1 \
	< /dev/null &
sleep 3

# flavor 2 is "STARTTLS" in the E-mail preferences
expect "STARTTLS, ESMTP login" "$(send_through smtptls1 $starttls_port 2)" \
	Sent
expect "STARTTLS to a server without it" \
	"$(send_through smtptls2 $plain_port 2)" Pending "does not offer STARTTLS"

$tool quit > /dev/null
rm -f /boot/home/mail/out/*
echo "$failures failure(s)"
[ $failures -eq 0 ]

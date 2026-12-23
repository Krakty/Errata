#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #14739: "Close and > Leave as 'New'" marked a new mail as read.
#
# Mail built the item from the read flag of the mail (MAIL:read) but
# labelled it with the status (MAIL:status). When the two disagree, as after
# the status was set back to "New" by an IMAP server or in a Tracker window,
# the item said "Leave as 'New'" and was the plain close, which marks the
# mail as read.
#
# Host-driven: opens a mail in the given Mail, picks the first item of
# "File > Close and" with the USB tablet (QMP input-send-event) and reads
# the status of the mail afterwards. Three mails: status "New" with a stale
# read flag, status "New" without a read flag, and a new mail that is closed
# with Alt-W (which has to mark it as read as before).
#
# Usage: leave_as_new_test.sh "<guest ssh command>" <QMP socket>
#	[Mail path in the guest]
# The guest screen must be 1280x800 with a USB tablet and the default
# fonts; needs socat on the host.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Mail}"
dir=/boot/home/leave_as_new_test

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.1
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

move()
{
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}]}}"
	sleep 0.3
}

click()
{
	move $1 $2
	qmp '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
	sleep 1
}

# $1: file name, $2: "flag" to add a read flag that says "read"
make_mail()
{
	$ssh "mkdir -p $dir; cd $dir; rm -f $1;
		printf 'From: Someone <someone@example.org>\nTo: user@example.org\nSubject: $1\nDate: Tue, 22 Dec 2026 10:00:00 +0000\nMIME-Version: 1.0\nContent-Type: text/plain; charset=utf-8\n\nHello.\n' > $1;
		addattr -t mime BEOS:TYPE text/x-email $1;
		addattr MAIL:status New $1;
		[ '$2' = flag ] && addattr -t int32 MAIL:read 2 $1;
		true" < /dev/null
}

open_mail()
{
	$ssh "kill \$(pidof Mail) > /dev/null 2>&1; sleep 1;
		$app $dir/$1 > /dev/null 2>&1 < /dev/null & sleep 5;
		hey Mail set Frame of Window 0 to 'BRect(40,40,640,540)' > /dev/null;
		sleep 1;
		hey Mail get Label of MenuItem 0 of Menu 'Close and ' of Menu 0 \
			of MenuBar of Window 0 | grep result" < /dev/null
}

status()
{
	$ssh "catattr MAIL:status $dir/$1 | sed 's/.* : //'" < /dev/null
}

leave()
{
	# "File", point at "Close and ", then the first item of its menu
	click 57 50
	move 83 100
	move 85 103
	sleep 1.5
	move 200 103
	click 270 104
	sleep 2
}

failed=0

# $1: mail, $2: expected status
check()
{
	result=$(status $1)
	echo "$1: status \"$result\", expected \"$2\""
	[ "$result" = "$2" ] || failed=1
	if $ssh "pidof Mail > /dev/null" < /dev/null; then
		echo "$1: Mail did not close the window"
		failed=1
	fi
}

make_mail stale-flag flag
open_mail stale-flag
leave
check stale-flag New

make_mail new
open_mail new
leave
check new New

make_mail closed
open_mail closed
qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "alt"}, {"type": "qcode", "data": "w"}]}}'
sleep 2
check closed Read

$ssh "kill \$(pidof Mail) > /dev/null 2>&1; rm -rf $dir" < /dev/null

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

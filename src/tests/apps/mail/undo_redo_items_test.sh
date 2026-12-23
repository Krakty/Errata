#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #1326: "Redo" in Mail's Edit menu was always enabled, and "Undo"
# stayed enabled when nothing was left to undo.
#
# The items were set from the undo state of BTextView, but the text of a
# message has an undo buffer of its own.
#
# Host-driven: opens a mail, then a new message in the given Mail, types
# with the keyboard (QMP), and reads whether "Undo" and "Redo" are enabled
# after each step. (Alt-C, a menu shortcut that changes nothing here, makes
# the window bring its menu items up to date as opening the menu does.)
#
# Usage: undo_redo_items_test.sh "<guest ssh command>" <QMP socket>
#	[Mail path in the guest]
# The guest screen must be 1280x800 with a USB tablet; needs socat on the
# host.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Mail}"
dir=/boot/home/undo_redo_items_test

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.3
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

# $@: qcodes of keys pressed together
keys()
{
	list=
	for code in "$@"; do
		list="$list${list:+, }{\"type\": \"qcode\", \"data\": \"$code\"}"
	done
	qmp "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [$list]}}"
}

click_text()
{
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $((300 * 32767 / 1279))}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $((400 * 32767 / 799))}}]}}" \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
	sleep 1
}

# prints "<undo> <redo>", each "TRUE" or "FALSE"
items()
{
	keys alt c
	sleep 1
	$ssh "for item in Undo Redo; do
			hey Mail get Enabled of MenuItem \$item of Menu Edit of MenuBar \
				of Window 0 | sed -n 's/.*\"result\".* : \\(.*\\)/\\1/p';
		done | tr '\n' ' ' | sed 's/ \$//'" < /dev/null
}

failed=0

# $1: step, $2: expected "<undo> <redo>"
expect()
{
	state=$(items)
	echo "$1: undo, redo enabled: $state (expected: $2)"
	[ "$state" = "$2" ] || failed=1
}

start()
{
	$ssh "kill \$(pidof Mail) > /dev/null 2>&1; sleep 1;
		$app $1 > /dev/null 2>&1 < /dev/null & sleep 5;
		hey Mail set Frame of Window 0 to 'BRect(40,40,640,540)' > /dev/null;
		sleep 1" < /dev/null
	click_text
}

$ssh "rm -rf $dir; mkdir -p $dir; cd $dir;
	printf 'From: Someone <someone@example.org>\nTo: user@example.org\nSubject: undo\nDate: Tue, 22 Dec 2026 10:00:00 +0000\nMIME-Version: 1.0\nContent-Type: text/plain; charset=utf-8\n\nHello.\n' > mail;
	addattr -t mime BEOS:TYPE text/x-email mail;
	addattr MAIL:status Read mail" < /dev/null

start $dir/mail
expect "a received mail" "FALSE FALSE"

start
expect "a new message" "FALSE FALSE"
keys x
expect "after typing" "TRUE FALSE"
keys alt z
expect "after undo" "FALSE TRUE"
keys shift alt z
expect "after redo" "TRUE FALSE"

$ssh "kill \$(pidof Mail) > /dev/null 2>&1; rm -rf $dir" < /dev/null

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

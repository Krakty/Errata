#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #5819: paste, undo, paste, undo in a new mail showed the alert
# "Inconsistency occurred in the undo/redo buffer."
#
# The text an undo removes was taken for the first half of a replacement,
# so the next insertion was recorded as "replaced" without the deletion
# that belongs to it.
#
# Host-driven: puts text on the clipboard, opens a new message in the
# given Mail, clicks into its text and sends Alt-V, Alt-Z, Alt-V, Alt-Z,
# Alt-V with the keyboard (QMP), counting the windows of Mail before the
# last paste (the alert would be a second one) and copying the text after.
#
# Usage: undo_after_undo_test.sh "<guest ssh command>" <QMP socket>
#	[Mail path in the guest]
# The guest screen must be 1280x800 with a USB tablet; needs socat on the
# host.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Mail}"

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

key()
{
	echo "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [{\"type\": \"qcode\", \"data\": \"alt\"}, {\"type\": \"qcode\", \"data\": \"$1\"}]}}"
}

$ssh "kill \$(pidof Mail) > /dev/null 2>&1; sleep 1;
	clipboard -c 'pasted text' > /dev/null;
	$app > /dev/null 2>&1 < /dev/null & sleep 5;
	hey Mail set Frame of Window 0 to 'BRect(40,40,640,540)' > /dev/null;
	sleep 1" < /dev/null

# click into the text of the message
qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $((300 * 32767 / 1279))}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $((400 * 32767 / 799))}}]}}" \
	'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
	'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
sleep 1
qmp "$(key v)" "$(key z)" "$(key v)" "$(key z)"
sleep 2

windows=$($ssh "hey Mail count Window | sed -n 's/.*\"result\".* : \([0-9]*\) .*/\1/p'" \
	< /dev/null)
echo "windows of Mail after paste, undo, paste, undo: $windows (expected: 1)"

# without an alert in the way a third paste and an "x" arrive in the text:
# copy all of it and look at the clipboard
qmp "$(key v)" '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "x"}]}}' \
	"$(key a)" "$(key c)"
sleep 1
text=$($ssh "clipboard -p" < /dev/null)
echo "text after another paste and \"x\": \"$text\" (expected: \"pasted textx\")"

$ssh "kill \$(pidof Mail) > /dev/null 2>&1" < /dev/null

if [ "$windows" = 1 ] && [ "$text" = "pasted textx" ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

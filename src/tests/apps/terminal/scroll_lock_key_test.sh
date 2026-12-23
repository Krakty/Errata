#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #11550: the Scroll Lock key went back through the history of the
# shell in Terminal.
#
# Scroll Lock, Pause and Print Screen arrive as the byte B_FUNCTION_KEY
# (0x10) like the function keys. Terminal knew F1 to F12 and wrote the byte
# of any other key as it was: Control-P, "previous line" of the history.
#
# Host-driven: runs "cat -v" in the given Terminal and presses a, Scroll
# Lock, Pause, b, Control-P and Return with the keyboard (QMP). Control-P
# typed as such must still arrive.
#
# Usage: scroll_lock_key_test.sh "<guest ssh command>" <QMP socket>
#	[Terminal path in the guest]
# Needs socat on the host; the Terminal window must become the active one.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Terminal}"
output=/boot/home/scroll_lock_key_test.out

key()
{
	list=
	for code in "$@"; do
		list="$list${list:+, }{\"type\": \"qcode\", \"data\": \"$code\"}"
	done
	echo "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [$list]}}"
}

$ssh "rm -f $output;
	$app /bin/sh -c 'cat -v > $output' > /dev/null 2>&1 < /dev/null &
	sleep 5" < /dev/null

{
	echo '{"execute": "qmp_capabilities"}'
	for command in "$(key a)" "$(key scroll_lock)" "$(key pause)" \
			"$(key b)" "$(key ctrl p)" "$(key ret)" "$(key ctrl d)"; do
		echo "$command"
		sleep 0.4
	done
} | socat - UNIX-CONNECT:"$qmp" > /dev/null
sleep 2

result=$($ssh "cat $output; rm -f $output" < /dev/null)
echo "the program read: \"$result\" (expected: \"ab^P\")"

if [ "$result" = "ab^P" ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

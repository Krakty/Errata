#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #16580: a StyledEdit window stopped drawing when the application
# was asked to quit with changed documents.
#
# BApplication asks each window from the application thread, with the
# window locked, and StyledEdit's window answers with a synchronous alert:
# until that is answered the window cannot handle anything, updates
# included. StyledEdit now posts the quit request to its windows instead,
# and each one asks in its own thread. A request of the shutdown process is
# still answered the old way, as it needs the answer: "false" cancels the
# shutdown.
#
# Host-driven. With two changed documents:
#	quit		asks like ProcessController does. Both documents show their
#				alert at once, and both windows are drawn again after they
#				are resized with the pointer (USB tablet, QMP); "Cancel"
#				keeps one document, "Don't save" closes the other; asked
#				again, the application quits.
#	shutdown	asks like the shutdown process does. One alert at a time;
#				"Cancel" answers "false" and keeps both documents; asked
#				again, "Don't save" twice answers "true" and the
#				application is gone.
#
# Usage: quit_alert_test.sh "<guest ssh command>" <QMP socket>
#	<StyledEdit path in the guest> <StyledEditQuitRequestTool path in the
#	guest>
# The guest screen must be 1280x800 with a USB tablet and the default
# fonts and decorator; needs socat on the host, and a directory for the
# screen dump (TMPDIR or /tmp).

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/StyledEdit}"
tool="${4:-/boot/home/StyledEditQuitRequestTool}"
signature=application/x-vnd.Haiku-StyledEdit
dir=/boot/home/quit_alert_test
dump="${TMPDIR:-/tmp}/quit_alert_test.$$.ppm"

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.15
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

position()
{
	echo "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $(($1 * 32767 / 1279))}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $(($2 * 32767 / 799))}}]}}"
}

# drags from $1,$2 by 60 pixels to the right and down
drag()
{
	qmp "$(position $1 $2)" \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
		"$(position $(($1 + 15)) $(($2 + 15)))" \
		"$(position $(($1 + 30)) $(($2 + 30)))" \
		"$(position $(($1 + 45)) $(($2 + 45)))" \
		"$(position $(($1 + 60)) $(($2 + 60)))" \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
	sleep 1
}

# Is the screen white from $1,$2 for 140 pixels to the right? (The text of a
# document is; its status bar is not.)
white()
{
	rm -f "$dump"
	qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$dump\"}}"
	sleep 1
	# a binary PPM: a short header, then three bytes for each pixel
	header=$(($(wc -c < "$dump") - 1280 * 800 * 3))
	other=$(dd if="$dump" bs=1 skip=$(($header + ($2 * 1280 + $1) * 3)) \
		count=420 2> /dev/null | od -An -v -tx1 | tr -s ' ' '\n' \
		| grep -c -v -e '^ff$' -e '^$')
	rm -f "$dump"
	[ "$other" = 0 ]
}

guest()
{
	$ssh "$1" < /dev/null
}

tool()
{
	guest "$tool $1 $signature $2" 2> /dev/null
}

count()
{
	tool list | grep -c " $1\$"
}

# waits until the application shows $1 alerts (not longer than 20 s)
wait_alerts()
{
	for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
		[ "$(count Alert)" = "$1" ] && break
		sleep 1
	done
	sleep 1
}

start()
{
	guest "kill \$(pidof StyledEdit) > /dev/null 2>&1; sleep 1;
		rm -rf $dir; mkdir -p $dir; cd $dir; echo one > a.txt; echo two > b.txt;
		$app a.txt b.txt > /dev/null 2>&1 < /dev/null & sleep 5;
		hey StyledEdit set Frame of Window a.txt to 'BRect(100,100,500,400)' \
			> /dev/null;
		hey StyledEdit set Frame of Window b.txt to 'BRect(600,300,1000,600)' \
			> /dev/null;
		hey StyledEdit set Text '[0' to '0]' of View textview of Window a.txt \
			to changed > /dev/null;
		hey StyledEdit set Text '[0' to '0]' of View textview of Window b.txt \
			to changed > /dev/null;
		sleep 1"
}

failed=0

# $1: what, $2: value, $3: expected
expect()
{
	echo "$1: $2 (expected: $3)"
	[ "$2" = "$3" ] || failed=1
}

echo "-- quit"
start
tool quit
wait_alerts 2
expect "alerts after the quit request" "$(count Alert)" 2

# the resize knobs of the two windows; afterwards the text is where the
# status bar was
drag 497 396
drag 997 596
if white 110 394; then drawn=yes; else drawn=no; fi
expect "a.txt drawn after resizing" $drawn yes
if white 610 594; then drawn=yes; else drawn=no; fi
expect "b.txt drawn after resizing" $drawn yes

# "Cancel" for one document, "Don't save" for the other
tool press "Alert 0 0" > /dev/null
wait_alerts 1
tool press "Alert 0 1" > /dev/null
wait_alerts 0
sleep 2
expect "alerts after answering" "$(count Alert)" 0
expect "documents left" "$(tool list | grep -c '\.txt$')" 1

tool quit
wait_alerts 1
expect "alerts after the second quit request" "$(count Alert)" 1
tool press "Alert 0 1" > /dev/null
wait_alerts 0
sleep 2
expect "application after \"Don't save\"" "$(tool list)" "not running"

echo "-- shutdown"
start
guest "$tool shutdown $signature > $dir/reply 2>&1 &"
wait_alerts 1
expect "alerts after the shutdown request" "$(count Alert)" 1
tool press "Alert 0 0" > /dev/null
wait_alerts 0
sleep 2
expect "reply after \"Cancel\"" "$(guest "cat $dir/reply")" "result=false"
expect "alerts after \"Cancel\"" "$(count Alert)" 0
expect "documents left" "$(tool list | grep -c '\.txt$')" 2

guest "$tool shutdown $signature > $dir/reply 2>&1 &"
wait_alerts 1
expect "alerts after the second shutdown request" "$(count Alert)" 1
tool press "Alert 0 1" > /dev/null
sleep 3
wait_alerts 1
expect "alerts after the first \"Don't save\"" "$(count Alert)" 1
tool press "Alert 0 1" > /dev/null
wait_alerts 0
sleep 2
expect "reply after \"Don't save\"" "$(guest "cat $dir/reply")" "result=true"
expect "application" "$(tool list)" "not running"

guest "kill \$(pidof StyledEdit) > /dev/null 2>&1; rm -rf $dir"

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

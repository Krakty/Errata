#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #4910: a text file dropped into a new mail could not be undone as
# a whole.
#
# The file was inserted line by line, each paragraph its own step to undo
# (and later "Undo" was not even enabled after a drop, ticket #1326). A
# last line without a line end was left out.
#
# Host-driven: opens a new message in the given Mail and a Tracker window
# with a text file of three paragraphs, the last without a line end; drags
# the file into the message with the USB tablet (QMP), copies the text of
# the message to look at it, presses Alt-Z once and looks again.
#
# Usage: drop_text_undo_test.sh "<guest ssh command>" <QMP socket>
#	[Mail path in the guest]
# The guest screen must be 1280x800 with a USB tablet and the default
# fonts; needs socat on the host.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Mail}"
dir=/boot/home/drop_text_undo_test

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.2
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

position()
{
	echo "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $(($1 * 32767 / 1279))}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $(($2 * 32767 / 799))}}]}}"
}

button()
{
	echo "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"btn\", \"data\": {\"button\": \"left\", \"down\": $1}}]}}"
}

key()
{
	echo "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [{\"type\": \"qcode\", \"data\": \"alt\"}, {\"type\": \"qcode\", \"data\": \"$1\"}]}}"
}

# prints the text of the message, line ends as "|"
text()
{
	$ssh "clipboard -c EMPTY > /dev/null" < /dev/null
	qmp "$(position 300 500)" "$(button true)" "$(button false)"
	sleep 0.5
	qmp "$(key a)" "$(key c)"
	sleep 1
	$ssh "clipboard -p | tr '\n' '|'" < /dev/null
}

$ssh "kill \$(pidof Mail) > /dev/null 2>&1; sleep 1;
	rm -rf $dir; mkdir -p $dir;
	printf 'first paragraph\n\nsecond paragraph\n\nlast line' > $dir/drop.txt;
	addattr -t mime BEOS:TYPE text/plain $dir/drop.txt;
	$app > /dev/null 2>&1 < /dev/null & sleep 5;
	hey Mail set Frame of Window 0 to 'BRect(40,300,640,780)' > /dev/null;
	open $dir; sleep 3;
	hey Tracker set Frame of Window '\"drop_text_undo_test\"' \
		to 'BRect(700,100,1100,300)' > /dev/null;
	hey Tracker set Frame of Window '\"drop_text_undo_test\"' \
		to 'BRect(700,100,1100,300)' > /dev/null;
	sleep 1" < /dev/null

# the file is the first item of the list, below the menu and the titles
qmp "$(position 740 150)" "$(button true)" "$(position 700 200)" \
	"$(position 600 300)" "$(position 400 450)" "$(position 300 500)" \
	"$(button false)"
sleep 2

expected='first paragraph||second paragraph||last line|'
dropped=$(text)
echo "after the drop: \"$dropped\""
echo "      expected: \"$expected\""

qmp "$(key z)"
sleep 1
undone=$(text)
echo "after one undo: \"$undone\" (expected: \"EMPTY|\")"

$ssh "kill \$(pidof Mail) > /dev/null 2>&1;
	hey Tracker quit Window '\"drop_text_undo_test\"' > /dev/null 2>&1;
	rm -rf $dir" < /dev/null

if [ "$dropped" = "$expected" ] && [ "$undone" = "EMPTY|" ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

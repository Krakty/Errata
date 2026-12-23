#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #16114: when the program an archive rule names is not installed
# (e.g. unrar), Expander said nothing: "Show contents" listed nothing, and
# "Expand" reported "File expanded" and opened the destination folder.
#
# At best it showed the shell's "command not found" among the errors that
# can be ignored, and then still reported success.
#
# Host-driven: adds a user rule whose listing and expanding commands do not
# exist, opens the given Expander on a file of that kind, clicks "Show
# contents" and then "Expand" with the USB tablet (QMP input-send-event) and
# looks for the alert "missingCommandAlert" among Expander's windows with
# hey each time. The user rules are restored afterwards.
#
# Usage: missing_command_alert_test.sh "<guest ssh command>" <QMP socket>
#	<Expander path in the guest>
# The guest screen must be 1280x800 with a USB tablet; needs socat on the
# host.

ssh="$1"
qmp="$2"
expander="${3:-/boot/system/apps/Expander}"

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

click()
{
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}]}}"
	sleep 0.3
	qmp '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
}

# $1: window title; prints 1 if Expander has such a window
# (asking a window that is waiting for an alert for its title times out)
window()
{
	$ssh "found=0;
		for i in 0 1 2 3; do
			hey $signature get Title of Window \$i 2> /dev/null \
				| grep -q '\"$1\"' && found=1;
		done;
		echo \$found" < /dev/null
}

# prints 1 if the alert is open, and closes it
alert()
{
	found=$(window missingCommandAlert)
	[ "$found" = 1 ] && $ssh "hey $signature quit Window missingCommandAlert \
		> /dev/null 2>&1" < /dev/null
	echo $found
}

signature=application/x-vnd.Haiku-Expander
rules=/boot/home/config/settings/expander/rules
file=/boot/home/missing_command_test.nocmd16114

$ssh "hey $signature quit > /dev/null 2>&1; sleep 1;
	kill \$(pidof $(basename $expander)) > /dev/null 2>&1;
	mkdir -p \$(dirname $rules);
	[ -f $rules ] && cp $rules $rules.test;
	printf '\"\"\\t.nocmd16114\\t\"no-such-lister-16114 %%s\"\\t\"no-such-expander-16114 %%s\"\\n' > $rules;
	echo test > $file;
	$expander $file > /dev/null 2>&1 < /dev/null & sleep 3;
	hey $signature set Frame of Window 0 to 'BRect(50,50,483,207)' > /dev/null;
	sleep 1" < /dev/null

# the "Show contents" check box
click 166 181
sleep 3
listing=$(alert)
echo "alert after \"Show contents\": $listing"

# The "Expand" button. If Expander has read what the shell wrote before the
# shell was gone, it asks whether to stop or to ignore the error: ignore it
# (Return is "Ignore").
click 103 182
sleep 3
if [ "$(window stopAlert)" = 1 ]; then
	echo "Expander asks whether to stop: ignore"
	qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "ret"}]}}'
	sleep 3
fi
expanding=$(alert)
echo "alert after \"Expand\": $expanding"

# without the alert Expander has opened the destination folder
$ssh "hey $signature quit > /dev/null 2>&1; sleep 1;
	kill \$(pidof $(basename $expander)) > /dev/null 2>&1;
	hey Tracker quit Window home > /dev/null 2>&1;
	rm -f $rules $file;
	[ -f $rules.test ] && mv $rules.test $rules" < /dev/null

if [ "$listing" = 1 ] && [ "$expanding" = 1 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

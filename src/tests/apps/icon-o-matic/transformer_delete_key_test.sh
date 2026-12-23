#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #18604: a transformer could not be removed with the Delete key.
# Selecting a transformer put the keyboard focus into the "Name" field of
# the property list, with the name selected, so Delete emptied the name
# and the transformer stayed.
#
# Host-driven: starts the given Icon-O-Matic, adds an empty shape and a
# "Stroke" transformer through the list menus with the USB tablet (QMP
# input-send-event), clicks the transformer, presses Delete and counts the
# items of the transformer list with hey.
#
# Usage: transformer_delete_key_test.sh "<guest ssh command>" <QMP socket>
#	[Icon-O-Matic path in the guest]
# The guest screen must be 1280x800 with a USB tablet and the default
# fonts; needs socat on the host.

ssh="$1"
qmp="$2"
app="${3:-/boot/system/apps/Icon-O-Matic}"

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

# $1: name of a list view; prints the number of its items
count()
{
	$ssh "hey $signature count Item of View '$1' of Window Icon-O-Matic" \
		< /dev/null 2> /dev/null | sed -n 's/.*"result".* : \([0-9]*\) .*/\1/p'
}

stop()
{
	# an icon with changes asks whether to save them: don't ask
	$ssh "kill \$(pidof $(basename $app)) > /dev/null 2>&1; sleep 1" \
		< /dev/null
}

signature=application/x-vnd.haiku-icon_o_matic

stop
$ssh "$app > /dev/null 2>&1 < /dev/null & sleep 4;
	hey $signature set Frame of Window Icon-O-Matic to \
		'BRect(70,70,920,770)' > /dev/null; sleep 1" < /dev/null

# "Shape" menu > "Add empty", then select the shape
click 150 354
click 110 376
click 120 378
# "Transformer" menu > "Add" > "Stroke"
click 150 499
move 90 521
sleep 1
click 265 541

shapes=$(count "shape list view")
before=$(count "transformer list view")
echo "shapes: $shapes, transformers: $before"
if [ "$shapes" != 1 ] || [ "$before" != 1 ]; then
	stop
	echo "FAIL (could not add a shape with a transformer)"
	exit 1
fi

# select the transformer and press Delete
click 120 522
qmp '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "delete"}]}}'
sleep 1

after=$(count "transformer list view")
echo "transformers after Delete: $after"
stop

if [ "$after" = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

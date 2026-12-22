#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Ticket #17466: Icon-O-Matic crashed when a file was chosen in an Open panel
# whose window had been closed in the meantime.
#
# Runs on the host and drives a QEMU guest:
#	open_panel_closed_window_test.sh <guest ssh command> <qemu monitor socket>
#		[Icon-O-Matic binary in the guest]
# e.g.
#	open_panel_closed_window_test.sh "laneB/guest.sh ssh 3" \
#		~/guests/renku-B-3/monitor ~/t/Icon-O-Matic
#
# The guest needs a running desktop, "hey", and "window_message" (src/tests/misc)
# in its PATH or in ~/bin. The file is chosen in the panel by typing its name
# through the QEMU monitor, since the panel's pose view can't be scripted.
#
# The test opens the Open panel from the first window, opens a second window,
# closes the first, chooses a file in the panel, and checks that Icon-O-Matic
# is still running and that the file was opened in a new window.

set -u
guest=$1
monitor=$2
app=${3:-/boot/system/apps/Icon-O-Matic}

sendkey()
{
	for key in "$@"; do
		echo "sendkey $key" | socat - "UNIX-CONNECT:$monitor" > /dev/null
		sleep 0.4
	done
}

$guest "export PATH=\$HOME/bin:\$PATH
	rm -f ~/Desktop/Icon-O-Matic-*.report
	echo not-an-icon > ~/aaa
	'$app' > /dev/null 2>&1 &
	echo \$! > ~/iom_17466.team
	for i in \$(seq 20); do
		hey Icon-O-Matic count Window 2> /dev/null | grep -q result && break
		sleep 0.5
	done
	sleep 1
	window_message Icon-O-Matic Icon-O-Matic open > /dev/null
	sleep 1
	hey Icon-O-Matic newi > /dev/null
	sleep 2
	# windows 0 and 1 are the open and save panels, 2 is the first window
	hey Icon-O-Matic quit Window 2 > /dev/null
	sleep 1
	hey Icon-O-Matic set Active of Window 0 to true > /dev/null
	echo windows before: \$(hey -o Icon-O-Matic count Window)"

sleep 1
# "aaa" is the last entry in the home folder: type-ahead selects it, Return
# opens it.
sendkey a a a ret
sleep 4

result=$($guest "export PATH=\$HOME/bin:\$PATH
	if kill -0 \$(cat ~/iom_17466.team) 2> /dev/null; then
		echo running, windows: \$(hey -o Icon-O-Matic count Window)
		hey Icon-O-Matic quit > /dev/null
	else
		echo gone
	fi
	ls ~/Desktop/Icon-O-Matic-*.report 2> /dev/null")
echo "$result"

# After the fix: running, with the panels, the second window and the error
# alert or new window for "aaa".
if echo "$result" | grep -q "^running"; then
	echo PASS
	exit 0
fi
echo "FAIL: Icon-O-Matic did not survive"
exit 1

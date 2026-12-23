#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #19502: hid_decode did not build anymore, as the HID parser it
# shares with the drivers had moved to hid_shared.
#
# Runs on the guest: decodes the report descriptor of a three button mouse
# and checks the report hid_decode prints.
#
# Usage: hid_decode_test.sh [<hid_decode path>]

hid_decode="${1:-hid_decode}"
descriptor=/tmp/hid_decode_test.$$

printf '\005\001\011\002\241\001\011\001\241\000\005\011\031\001\051\003\025\000\045\001\225\003\165\001\201\002\225\001\165\005\201\001\005\001\011\060\011\061\025\201\045\177\165\010\225\002\201\006\300\300' \
	> $descriptor
output=$("$hid_decode" $descriptor 2>&1)
status=$?
rm -f $descriptor

echo "$output" | head -6
echo "exit status $status"

if [ $status = 0 ] && echo "$output" | grep -q 'item count: 6' \
	&& echo "$output" | grep -q 'report size: 24 bits = 3 bytes' \
	&& echo "$output" | grep -q 'usage : 0x00010031'; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

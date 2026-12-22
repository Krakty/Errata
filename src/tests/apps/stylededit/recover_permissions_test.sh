#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #19884: when the file of an open document was removed and the
# user chose "Recover", StyledEdit wrote the file anew with the default
# permissions, e.g. without the executable bit of a script.
#
# Host-driven: opens an executable file in StyledEdit on the guest, removes
# it, answers "Recover" with the keyboard through the QEMU monitor, and
# checks the permissions of the recovered file.
#
# Usage: recover_permissions_test.sh "<guest ssh command>" <monitor socket>
#	[<StyledEdit path>]
# Needs socat on the host.

ssh="$1"
monitor="$2"
styledEdit="${3:-/boot/system/apps/StyledEdit}"

key()
{
	echo "sendkey $1" | socat - UNIX-CONNECT:"$monitor" > /dev/null
	sleep 0.5
}

$ssh "mkdir -p /boot/home/recover-test; rm -f /boot/home/recover-test/runme;
	printf '#!/bin/sh\necho hi\n' > /boot/home/recover-test/runme;
	chmod 754 /boot/home/recover-test/runme;
	$styledEdit /boot/home/recover-test/runme > /dev/null 2>&1 &
	echo \$! > /boot/home/recover-test/team; sleep 3;
	rm /boot/home/recover-test/runme; sleep 2" < /dev/null

# "File was removed, recover it?": make the alert the active window (the
# application was started from ssh), move the focus from nothing to the
# first button, "Recover", and press it
$ssh 'hey StyledEdit set Active of Window "Alert" to true' < /dev/null \
	> /dev/null
sleep 1
key tab
key spc
sleep 2

mode=$($ssh "stat -c %a /boot/home/recover-test/runme 2> /dev/null;
	kill \$(cat /boot/home/recover-test/team)" < /dev/null)
echo "permissions after recovering: ${mode:-<no file>} (expected 754)"

if [ "$mode" = "754" ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

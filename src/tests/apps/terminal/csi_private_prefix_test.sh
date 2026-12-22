#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #20462: Terminal ran "CSI > Ps m" (XTMODKEYS) and other sequences
# with a "<", "=" or ">" prefix as if the prefix were not there, e.g.
# "CSI > 4 ; 1 m" turned on underline and bold (SGR 4;1).
#
# Host-driven: renders "AB" once plainly and once after the sequence in a
# Terminal window at the same place, takes a screenshot of each through the
# QEMU monitor and compares them. Passes if they are identical.
#
# Usage: csi_private_prefix_test.sh "<guest ssh command>" <monitor socket>
#	<Terminal path> <work directory>
# Needs socat and ImageMagick on the host.

ssh="$1"
monitor="$2"
terminal="${3:-/boot/system/apps/Terminal}"
work="${4:-.}"

shoot()
{
	# $1: the sequence to send before "AB", $2: image name
	$ssh "$terminal -t csi-test /bin/sh -c \"printf '\\033[?25l$1AB\\033[0m'; sleep 30\" > /dev/null 2>&1 & echo \$! > /boot/home/csi-test.team; sleep 3; hey Terminal set Frame of Window 0 to 'BRect(100,100,500,300)' > /dev/null; hey Terminal set Active of Window 0 to true > /dev/null; sleep 2" < /dev/null
	# wake up the screen in case the screen saver blanked it
	echo "sendkey shift" | socat - UNIX-CONNECT:"$monitor" > /dev/null
	sleep 2
	echo "screendump $work/$2.ppm" | socat - UNIX-CONNECT:"$monitor" > /dev/null
	sleep 1
	$ssh 'kill $(cat /boot/home/csi-test.team); rm /boot/home/csi-test.team' < /dev/null
	sleep 1
	magick "$work/$2.ppm" -crop 400x200+100+100 +repage "$work/$2.png"
}

shoot "" plain
shoot "\\033[>4;1m" xtmodkeys
shoot "\\033[=7m" equals

status=0
for image in xtmodkeys equals; do
	diff=$(magick compare -metric AE "$work/plain.png" "$work/$image.png" \
		null: 2>&1 | cut -d' ' -f1)
	echo "$image: $diff pixels differ from plain"
	if [ "$diff" != "0" ]; then
		status=1
	fi
done

if [ $status -eq 0 ]; then
	echo PASS
else
	echo FAIL
fi
exit $status

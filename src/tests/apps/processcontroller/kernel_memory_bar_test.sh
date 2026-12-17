#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #7311: the "System resources & caches" bar of ProcessController's
# "Memory usage" menu left stray vertical lines behind, and its two values
# stopped updating while the menu was open.
#
# The kernel counts cached pages apart from used pages, so the cache is often
# bigger than the committed memory. The bar was drawn as if the cache were a
# part of the committed memory, and its incremental update then painted
# slivers of kernel blue beyond the end of the bar. The values were redrawn
# only when "cached * FLT_MAX + committed" changed, which is infinity in
# float arithmetic, so it never did.
#
# Host-driven: runs the given ProcessController in a window on the guest,
# opens its "Memory usage" menu with the USB tablet (QMP input-send-event),
# makes the file cache grow by reading new files, and takes screenshots of
# the first menu row. Passes if the kernel blue part of the bar is one run of
# pixels starting at the left of the bar in every screenshot, and the values
# changed when the bar did.
#
# Usage: kernel_memory_bar_test.sh "<guest ssh command>" <QMP socket>
#	<ProcessController path in the guest> <host work directory>
# The guest screen must be 1280x800 with a USB tablet; needs socat and
# ImageMagick on the host.

ssh="$1"
qmp="$2"
pc="${3:-/boot/system/apps/ProcessController}"
work="${4:-.}"

qmp()
{
	# $@: QMP commands (JSON), sent after the capabilities negotiation
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.1
		done
		sleep 0.3
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

click()
{
	# $1, $2: screen position; the tablet axes run from 0 to 32767
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [
		{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}},
		{\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}]}}" \
		"{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [
		{\"type\": \"btn\", \"data\": {\"button\": \"left\", \"down\": true}}]}}" \
		"{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [
		{\"type\": \"btn\", \"data\": {\"button\": \"left\", \"down\": false}}]}}"
}

move()
{
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [
		{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}},
		{\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}]}}"
}

key()
{
	qmp "{\"execute\": \"send-key\", \"arguments\": {\"keys\": [
		{\"type\": \"qcode\", \"data\": \"$1\"}]}}"
}

shoot()
{
	qmp "{\"execute\": \"screendump\", \"arguments\": {\"filename\": \"$work/$1.ppm\"}}"
	magick "$work/$1.ppm" "$work/$1.png"
	rm -f "$work/$1.ppm"
}

# Make sure ProcessController is in the Deskbar, so that starting it asks
# only "already installed" (answered with Return) and then opens its window.
$ssh "kill \$(pidof ProcessController) 2> /dev/null; sleep 1
	$pc -deskbar; sleep 2; rm -f /boot/home/pc-test-*;
	$pc > /dev/null 2>&1 & sleep 3" < /dev/null
key ret
sleep 2
$ssh "hey ProcessController set Frame of Window 0 to 'BRect(100,150,137,186)'" \
	< /dev/null > /dev/null
sleep 1

# Open the menu, then the "Memory usage" submenu (the second item).
click 118 168
sleep 1
move 170 190
sleep 2

# Grow the file cache while the menu is open.
$ssh "(for i in 1 2 3 4 5 6; do
		dd if=/dev/urandom of=/boot/home/pc-test-\$i bs=1M count=150 2> /dev/null
		cat /boot/home/pc-test-\$i > /dev/null; sleep 1
	done) > /dev/null 2>&1 < /dev/null &" < /dev/null

status=0
for i in 1 2 3 4 5 6 7 8 9 10; do
	shoot shot$i
	# kernel blue (20,20,231) pixels in the first row of the submenu
	# (vertically centred on the pointer): first x, count, number of runs
	set -- $(magick "$work/shot$i.png" -crop 1100x1+180+190 +repage txt:- \
		| awk -F'[,:]' '/#1414E7/ { x = $1; if (!n) first = x;
				if (x != last + 1) n++; last = x; count++ }
			END { print first + 180, count + 0, n + 0 }')
	echo "screenshot $i: $2 pixel(s) of kernel blue in $3 run(s)"
	if [ "$3" != 1 ]; then
		status=1
	fi
	eval "start$i=$1 blue$i=$2"
	sleep 2
done
key esc
key esc

# The bar changed between the first and the last screenshot (the cache
# grew); so must the values left of it.
x=$((start1 - 310))
values=$(magick "$work/shot1.png" "$work/shot10.png" -compose difference \
	-composite -crop 300x16+$x+182 -format '%[fx:maxima]' info:)
echo "kernel blue: $blue1 -> $blue10 pixels; values changed: $values"
if [ "$blue1" != "$blue10" ] && [ "$values" = 0 ]; then
	echo "values were not redrawn"
	status=1
fi

sleep 1
$ssh 'rm -f /boot/home/pc-test-*; kill $(pidof ProcessController)' \
	< /dev/null > /dev/null 2>&1

if [ $status -eq 0 ]; then
	echo PASS
else
	echo FAIL
fi
exit $status

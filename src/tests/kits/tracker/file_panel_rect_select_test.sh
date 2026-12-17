#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19567: selecting files with a rubber band in an open panel
# did not enable its Open button.
#
# This test runs on the host of a QEMU guest: it drives the guest's keyboard
# and PS/2 mouse (Haiku's default speed and acceleration, 1280x800 screen)
# through the QEMU monitor and the guest through ssh. It opens StyledEdit's
# open panel (StyledEdit, or the binary given, with the libtracker.so in its
# lib folder), goes to a folder of six files, selects them with a rubber
# band and asks the panel whether its default button is enabled.
#
# Usage: file_panel_rect_select_test.sh <QEMU monitor socket> <StyledEdit>
#	<ssh command...>
monitor=$1
styledEdit=$2
shift 2
ssh=("$@")

mon() { echo "$1" | socat - UNIX-CONNECT:"$monitor" > /dev/null; }
move() {
	for ((i = 0; i < $1; i++)); do
		mon "mouse_move $2 $3"
		sleep 0.03
	done
}
enabled() {
	"${ssh[@]}" "hey StyledEdit get Enabled of View 'default button' of View 0 \
		of Window 0 | sed -n 's/.*: //p'"
}

"${ssh[@]}" "rm -rf ~/fp; mkdir ~/fp; for i in 1 2 3 4 5 6; do echo \$i > ~/fp/file\$i; done
	cd ~; ($styledEdit < /dev/null > /dev/null 2>&1 &); sleep 3"
mon "sendkey alt-o"
sleep 2
"${ssh[@]}" "hey StyledEdit set Frame of Window 0 to 'BRect(100,100,700,500)' > /dev/null"
sleep 1
# The panel starts in the home folder: type ahead to "fp" and open it.
for key in f p ret; do
	mon "sendkey $key"
	sleep 0.5
done
sleep 1
before=$(enabled)

# Rubber band from below the rows up and left over all six files.
move 20 -100 -100
move 48 4 4
move 37 4 0
mon "mouse_button 1"
sleep 0.3
move 25 -4 -4
move 14 -4 0
sleep 0.5
mon "mouse_button 0"
sleep 1
after=$(enabled)

"${ssh[@]}" "hey StyledEdit quit > /dev/null 2>&1; rm -rf ~/fp"
echo "Open button enabled before the selection: $before, after: $after"
if [ "$after" = TRUE ]; then
	echo "PASS: the rubber band selection enabled the Open button"
	exit 0
fi
echo "FAIL: the Open button stayed disabled"
exit 1

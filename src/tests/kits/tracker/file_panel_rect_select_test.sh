#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19567: selecting files with a rubber band in an open panel
# did not enable its Open button.
#
# This test runs on the host of a QEMU guest: it drives the guest's keyboard
# and USB tablet through QMP (qmp_input.py, absolute positions on a 1280x800
# screen) and the guest through ssh. The guest needs a usb-tablet and a QMP
# socket. It opens StyledEdit's
# open panel (StyledEdit, or the binary given, with the libtracker.so in its
# lib folder), goes to a folder of six files, selects them with a rubber
# band and asks the panel whether its default button is enabled.
#
# Usage: file_panel_rect_select_test.sh <QMP socket> <StyledEdit>
#	<ssh command...>
qmp=$1
styledEdit=$2
shift 2
ssh=("$@")

input() { python3 "$(dirname "$0")/qmp_input.py" "$qmp" "$@"; }
enabled() {
	"${ssh[@]}" "hey StyledEdit get Enabled of View 'default button' of View 0 \
		of Window 0 | sed -n 's/.*: //p'"
}

"${ssh[@]}" "rm -rf ~/fp; mkdir ~/fp; for i in 1 2 3 4 5 6; do echo \$i > ~/fp/file\$i; done
	cd ~; ($styledEdit < /dev/null > /dev/null 2>&1 &); sleep 3"
input key alt-o
sleep 2
"${ssh[@]}" "hey StyledEdit set Frame of Window 0 to 'BRect(100,100,700,500)' > /dev/null"
sleep 1
# The panel starts in the home folder: type ahead to "fp" and open it.
input key f , sleep 0.4 , key p , sleep 0.4 , key ret
sleep 1
before=$(enabled)

# The list rows are 20 pixels apart, file1 at y 188 to file6 at y 288 (window
# frame 100,100 - 700,500). Rubber band from below the rows up and left over
# all six files.
input move 560 380 , sleep 0.3 , down , path 560 380 560 182 25 , \
	path 560 182 250 182 15 , sleep 0.5 , up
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

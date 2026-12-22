#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Ticket #7954: StyledEdit shows a text file only up to its first NUL byte,
# and saving the document wrote that truncated text over the file, so
# everything after the NUL byte was lost.
#
# Runs on the guest: creates a text file with a NUL byte in the middle,
# opens it in StyledEdit, asks the window to save (File > Save, by
# scripting), and checks that the file on disk is unchanged.
#
# Usage: nul_byte_save_test.sh [<StyledEdit path>]

styledEdit="${1:-/boot/system/apps/StyledEdit}"
dir=/boot/home/nul-byte-save-test
file=$dir/nul.txt

rm -rf $dir
mkdir -p $dir
printf 'first line\nbefore the NUL\000after the NUL\nlast line\n' > $file
before=$(sha256sum $file | cut -d' ' -f1)
size=$(stat -c %s $file)

if hey StyledEdit get Name > /dev/null 2>&1; then
	echo "SKIP: quit StyledEdit first"
	exit 2
fi

$styledEdit $file > /dev/null 2>&1 &
team=$!
sleep 3

# MENU_SAVE ('MSav') to the document window
hey StyledEdit MSav of Window nul.txt > /dev/null 2>&1
sleep 2

after=$(sha256sum $file | cut -d' ' -f1)
hey StyledEdit quit > /dev/null 2>&1; kill $team 2> /dev/null
echo "size before: $size bytes, after saving: $(stat -c %s $file) bytes"

if [ "$before" = "$after" ]; then
	echo PASS
	exit 0
fi
echo "FAIL: saving changed the file; the text after the NUL byte is lost"
exit 1

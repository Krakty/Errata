#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #20114: after the folder of an open document was renamed,
# StyledEdit failed to save the document with "General system error": it
# still used the folder's old name.
#
# Host-driven: opens a file in StyledEdit on the guest, renames its folder,
# types a character and saves with the keyboard through the QEMU monitor,
# and checks that the file in the renamed folder has the change.
#
# Usage: save_renamed_folder_test.sh "<guest ssh command>" <monitor socket>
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

base=/boot/home/save-renamed-folder-test
$ssh "rm -rf $base; mkdir -p $base/before; echo hello > $base/before/doc.txt;
	$styledEdit $base/before/doc.txt > /dev/null 2>&1 &
	echo \$! > $base/team; sleep 3;
	mv $base/before $base/after; sleep 1;
	hey StyledEdit set Active of Window doc.txt to true" < /dev/null \
	> /dev/null

# add an "x" at the end of the text, and save
key end
key x
key alt-s
sleep 2

content=$($ssh "cat $base/after/doc.txt; kill \$(cat $base/team)" < /dev/null)
echo "content of the renamed folder's doc.txt after saving: $content"

if [ "$content" = "hellox" ]; then
	echo PASS
	exit 0
fi
echo "FAIL: expected \"hellox\""
exit 1

#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #10003: with single window navigation, "Open parent" in one of
# Deskbar's automatic folders (Applications, Preferences, ...) did nothing.
# Those folders are virtual directories, and so is their parent.
#
# This test runs on the host of a QEMU guest: it turns on single window
# navigation, restarts Tracker (the installed one, or the binary given, with
# the libtracker.so in its lib folder), opens the "Applications" virtual
# directory, sends Command-Up (Open parent) through QMP and counts the
# windows of Tracker. The settings are restored at the end.
#
# Usage: open_parent_virtual_dir_test.sh <QMP socket> <Tracker> <ssh command...>
qmp=$1
tracker=$2
shift 2
ssh=("$@")

key() {
	{
		echo '{"execute": "qmp_capabilities"}'
		echo '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "alt"}, {"type": "qcode", "data": "up"}]}}'
		sleep 0.5
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

titles() {
	"${ssh[@]}" 'for i in 0 1 2 3 4 5; do
		hey Tracker get Title of Window $i 2> /dev/null | sed -n "s/.*: \"\(.*\)\"/\1/p"
	done | grep -v -e "^Desktop$" -e "^Tracker status$" | sort | tr "\n" ","'
}

settings='~/config/settings/Tracker/TrackerSettings'
# Tracker writes its settings when it quits: wait until it is gone.
quit='hey Tracker quit > /dev/null 2>&1
	for i in 1 2 3 4 5 6 7 8 9 10; do pidof Tracker > /dev/null || break; sleep 1; done'
"${ssh[@]}" "$quit
	cp $settings $settings.saved
	sed -i 's/SingleWindowBrowse off/SingleWindowBrowse on/' $settings
	($tracker < /dev/null > /dev/null 2>&1 &); sleep 3
	sleep 1"
# close windows restored from the last session
for t in $(titles | tr ',' ' '); do
	"${ssh[@]}" "hey Tracker quit Window '$t' > /dev/null 2>&1"
done
"${ssh[@]}" 'open "$(ls -d /tmp/tracker/virtual-directories/*/Applications | head -1)"
	sleep 2'
before=$(titles)
key
sleep 2
after=$(titles)

"${ssh[@]}" "$quit
	mv $settings.saved $settings
	(open /system/Tracker < /dev/null > /dev/null 2>&1 &); sleep 2"
echo "single window navigation on; Tracker windows before Open parent: $before after: $after"
case ",$after" in
	*,menu_entries,*)
		echo "PASS: Open parent opened the parent virtual directory"
		exit 0
		;;
esac
echo "FAIL: Open parent did nothing"
exit 1

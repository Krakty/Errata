#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Ticket #9384: StyledEdit did not notice when another program appended to
# the document while keeping the file open (like syslog_daemon does with
# /var/log/syslog): BFS only sends interim stat notifications for a file
# that is still open, and StyledEdit did not watch for them. It only
# offered to reload the document after the writer closed the file.
#
# Runs on the guest: opens a file in StyledEdit, appends to it from a shell
# that keeps the file open, and checks that StyledEdit shows its
# "was modified by another application" alert while the file is still open.
#
# Usage: open_file_append_test.sh [<StyledEdit path>]

styledEdit="${1:-/boot/system/apps/StyledEdit}"
dir=/boot/home/open-file-append-test
file=$dir/log.txt

if hey StyledEdit get Name > /dev/null 2>&1; then
	echo "SKIP: quit StyledEdit first"
	exit 2
fi

rm -rf $dir
mkdir -p $dir
echo "first line" > $file

$styledEdit $file > /dev/null 2>&1 &
team=$!
sleep 3

# append, and keep the file open while looking for the alert
# (BFS sends interim notifications at most once a second per open file,
# counting from the open)
exec 3>> $file
sleep 2
echo "appended while open" >&3
sleep 2

alert=no
for i in 0 1 2 3 4; do
	title=$(timeout 3 hey StyledEdit get Title of Window $i 2> /dev/null \
		| grep result)
	case "$title" in
		*'"Alert"'*) alert=yes ;;
	esac
done
exec 3>&-

kill $team 2> /dev/null
echo "reload alert shown while the writer kept the file open: $alert"

if [ $alert = yes ]; then
	echo PASS
	exit 0
fi
echo "FAIL: StyledEdit did not notice the change"
exit 1

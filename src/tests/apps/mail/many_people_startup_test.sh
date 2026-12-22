#!/bin/sh
#
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Tickets #18208 and #16906: with many people files, opening a Mail window
# took many seconds to minutes. Every address pop-up menu rebuilt itself
# completely for each person the people query reported, and AddListener()
# replays every known person: quadratic work, with app_server round trips for
# each submenu, on the thread that opens the window.
#
# The test creates people files in a fresh folder on the boot volume, starts
# Mail (which opens a new message window), and measures how long it takes
# until the window is shown. It fails when that takes longer than the limit.
#
# usage: many_people_startup_test.sh [mail binary] [people] [limit in ms]
# Run it in a desktop session; it needs "hey". The people files are removed
# afterwards. A running Mail is asked to quit first.

mail=${1:-/boot/system/apps/Mail}
count=${2:-1000}
limit=${3:-3000}

dir=/boot/home/many_people_startup_test.$$
trap 'hey Mail quit > /dev/null 2>&1; rm -rf "$dir"' EXIT
hey Mail quit > /dev/null 2>&1
mkdir -p "$dir" || exit 2

echo "creating $count people files in $dir"
i=1
while [ $i -le $count ]; do
	f=$dir/person$i
	touch "$f"
	addattr -t mime BEOS:TYPE application/x-person "$f"
	addattr META:name "Person $i" "$f"
	addattr META:email "person$i@example.com" "$f"
	addattr META:group "group$((i % 5))" "$f"
	i=$((i + 1))
done
found=$(query "META:email==person*@example.com" | grep -c "^$dir/")
echo "query finds $found of them"
sleep 2

echo "mail: $mail"
start=$(system_time)
"$mail" > /dev/null 2>&1 &
hidden=
tries=0
while [ $tries -lt 1800 ]; do
	hidden=$(hey -o Mail get Hidden of Window 0 2>/dev/null)
	[ "$hidden" = "false" ] && break
	sleep 0.1
	tries=$((tries + 1))
done
end=$(system_time)
ms=$(( (end - start) / 1000 ))

if [ "$hidden" != "false" ]; then
	echo "FAIL: no Mail window shown after $ms ms"
	exit 1
fi
echo "Mail window shown after $ms ms"

# the address menus still have to list everyone when they are opened
title=$(hey -o Mail get Title of Window 0 2>/dev/null)
echo "window: $title"

if [ $ms -gt $limit ]; then
	echo "FAIL: took longer than $limit ms"
	exit 1
fi
echo "ok"
exit 0

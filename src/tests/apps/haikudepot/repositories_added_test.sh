#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #17417: a repository added while HaikuDepot runs (pkgman add-repo,
# the Repositories preferences) only appeared in its Repositories menu, with
# its packages, after a restart of HaikuDepot.
# Usage: repositories_added_test.sh <repository name> <repository URL>
#        [path to HaikuDepot]
# Needs a running desktop and network access; runs as root. The repository
# given must be configured: it is dropped, HaikuDepot is started, the
# repository is added again with pkgman and the menu must list it within a
# minute, without any action in HaikuDepot.
set -u
name=$1
url=$2
app=${3:-/boot/system/apps/HaikuDepot}
hd() { hey "$pid" "$@" 2>/dev/null; }
menuItems() {
	local n i
	n=$(hd count MenuItem of Menu Repositories of View 0 of Window 0 \
		| awk '/result/ { print $4 }')
	for i in $(seq 0 $((${n:-0} - 1))); do
		hd get Label of MenuItem "$i" of Menu Repositories of View 0 \
			of Window 0 | sed -n 's/.*: "\(.*\)"$/\1/p'
	done
}
waitStable() {
	local last= stable=0 i
	for i in $(seq 90); do
		sleep 2
		items=$(menuItems)
		if [ -n "$items" ] && [ "$items" = "$last" ]; then
			stable=$((stable + 1))
			[ $stable -ge 8 ] && break
		else
			stable=0
		fi
		last=$items
	done
}

echo yes | pkgman drop-repo "$name" > /dev/null

"$app" > /dev/null 2>&1 &
pid=$!
waitStable
echo "menu before add-repo:" $(echo "$items" | grep -v '^$' | tr '\n' ' ')

pkgman add-repo "$url" > /dev/null
found=0
for i in $(seq 30); do
	sleep 2
	items=$(menuItems)
	if echo "$items" | grep -qxF "$name"; then
		found=1
		break
	fi
done
echo "menu after add-repo:" $(echo "$items" | grep -v '^$' | tr '\n' ' ')

hd quit > /dev/null
sleep 1
kill "$pid" 2>/dev/null

if [ $found = 1 ]; then
	echo PASS
	exit 0
fi
echo "FAIL: $name is not in the menu"
exit 1

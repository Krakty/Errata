#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #20536: HaikuDepot's Repositories menu lists only the repositories
# that HaikuDepotServer knows about; repositories added locally vanish from
# it once the server's repository data has been processed.
# Usage: repositories_menu_test.sh [path to HaikuDepot]
# Needs a running desktop, network access and at least one configured
# repository that HaikuDepotServer does not know (for example one added with
# "pkgman add-repo"). Starts HaikuDepot, waits for the repository data, and
# checks that every repository "pkgman list-repos" shows is in the menu.
set -u
app=${1:-/boot/system/apps/HaikuDepot}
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

# Repository names are indented with spaces, their properties with tabs.
repos=$(pkgman list-repos | grep -v $'^\t' \
	| sed 's/^[[:space:]]*//; s/[[:space:]]*$//' | grep -v '^$')
echo "configured repositories:" $repos

"$app" > /dev/null 2>&1 &
pid=$!
# The menu is rebuilt when the server data has been processed; wait for it to
# stop changing.
last= stable=0
for i in $(seq 90); do
	sleep 2
	items=$(menuItems)
	if [ -n "$items" ] && [ "$items" = "$last" ]; then
		stable=$((stable + 1))
		[ $stable -ge 10 ] && break
	else
		stable=0
	fi
	last=$items
done
hd quit > /dev/null
sleep 1
kill "$pid" 2>/dev/null

echo "Repositories menu:" $(echo "$items" | grep -v '^$' | tr '\n' ' ')
fail=0
while read -r repo; do
	if ! echo "$items" | grep -qxF "$repo"; then
		echo "missing from the menu: $repo"
		fail=1
	fi
done <<< "$repos"
[ $fail = 0 ] && echo PASS || echo FAIL
exit $fail

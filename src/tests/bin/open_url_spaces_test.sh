#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #16405: "open" failed on a URL with spaces, as programs pass them
# (e.g. an OAuth "scope=a b" parameter): BUrl rejected it, and open then
# tried it as a file.
#
# Usage: open_url_spaces_test.sh [<open>]
# Runs on Haiku with WebPositive as the preferred http application. Opens a
# local http URL with spaces, checks that the browser was started with the
# space-encoded URL, and quits it again.

open=${1:-open}
url="http://localhost/open-test a?scope=x y"
# ps cuts the argument list short, so check only the start
expected="http://localhost/open-test%20a"

kill_browsers()
{
	for team in $(ps | grep "^/boot/system/apps/WebPositive" \
			| awk '{ print $(NF - 3) }'); do
		kill $team
	done
}

kill_browsers
"$open" "$url"
result=$?
sleep 4
started=$(ps | grep "^/boot/system/apps/WebPositive" | head -1)
kill_browsers

echo "open \"$url\": exit $result"
echo "browser: ${started:-<none>}"

case "$started" in
	*"$expected"*)
		if [ $result -eq 0 ]; then
			echo PASS
			exit 0
		fi
		;;
esac
echo "FAIL: expected exit 0 and a browser showing $expected"
exit 1

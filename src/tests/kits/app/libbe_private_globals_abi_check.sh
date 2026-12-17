#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Copyright 2026, RenkuOS.
#
# Checks that libbe's exported private data symbols keep their sizes.
# Binaries built against the private headers (Tracker add-ons, applications
# using BPrivate) access BPrivate::gLooperList and BPrivate::gDefaultTokens
# directly; the mangled names do not encode the type, so a change of type or
# size would break them silently.
#
# Usage: libbe_private_globals_abi_check.sh <reference libbe.so> <new libbe.so>
# Runs on the build host (binutils nm) or on Haiku. Exit status 0 when every
# symbol exists in both with the same size.

if [ $# -ne 2 ]; then
	echo "usage: $0 <reference libbe.so> <new libbe.so>" >&2
	exit 2
fi

symbols="gLooperList gDefaultTokens"
status=0

size_of()
{
	# x86_64: _ZN8BPrivate11gLooperListE, gcc2: _8BPrivate.gLooperList
	nm -D -S "$1" | awk -v s="$2" \
		'$4 ~ ("BPrivate(\\.|[0-9]+)" s "(E)?(@|$)") { print $2; exit }'
}

for symbol in $symbols; do
	old=$(size_of "$1" "$symbol")
	new=$(size_of "$2" "$symbol")
	if [ -z "$old" ] || [ -z "$new" ]; then
		echo "FAIL: $symbol missing (reference '$old', new '$new')"
		status=1
	elif [ "$old" != "$new" ]; then
		echo "FAIL: $symbol size changed from 0x$old to 0x$new"
		status=1
	else
		echo "PASS: $symbol size 0x$new"
	fi
done

exit $status

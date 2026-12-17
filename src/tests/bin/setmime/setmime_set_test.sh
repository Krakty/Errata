#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# setmime -set/-add/-force/-dump must work on the type given on the command
# line. setmime passed BMimeType::Type() back to BMimeType::SetTo(), which
# frees that string before copying it: the type became garbage and setmime
# failed with "could not install mimetype '<garbage>'".
#
# Usage: setmime_set_test.sh [setmime binary]
setmime=${1:-setmime}
type=text/x-renkuos-setmime-test
failures=0

check() {
	if [ "$1" = 0 ]; then
		echo "  ok  : $2"
	else
		echo "  FAIL: $2"
		failures=$((failures + 1))
	fi
}

"$setmime" -remove $type > /dev/null 2>&1

"$setmime" -set $type -short "Setmime test" -attribute test:volume \
	-attrName Volume -attrType LONG -attrWidth 60 > /dev/null 2>&1
check $? "-set installs a new type with an attribute"

dump=$("$setmime" -dumpAll $type 2>&1)
check $? "-dump the type"
echo "$dump" | grep -q "Setmime test"
check $? "the short description is set"
echo "$dump" | grep -q "test:volume"
check $? "the attribute is set"

"$setmime" -remove $type > /dev/null 2>&1
check $? "-remove the type"

echo "$failures failure(s)"
[ $failures = 0 ]

#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #9976: choosing an encoding in "Document > Text encoding" did
# nothing.
#
# The menu items reload the document with the encoding they name, but the
# code that turns "next" and "previous" (the shortcuts) into an encoding
# also replaced every other name by the encoding the document already had.
#
# Runs on the guest: opens an ISO-8859-2 file in StyledEdit, sends its
# window what the items "ISO West European" and "ISO East European" send, and
# reads the text back.
#
# Usage: encoding_menu_test.sh [<StyledEdit path> [<window_message path>]]

styledEdit="${1:-/boot/system/apps/StyledEdit}"
window_message="${2:-./window_message}"
dir=/boot/home/encoding_menu_test
file=$dir/latin.txt

if pidof StyledEdit > /dev/null; then
	echo "SKIP: quit StyledEdit first"
	exit 2
fi

rm -rf $dir
mkdir -p $dir
# "naive" with the byte 0xef: a d with caron in ISO-8859-2, an i with
# diaeresis in ISO-8859-1
printf 'na\357ve\n' > $file
addattr be:encoding ISO-8859-2 $file

text()
{
	hey StyledEdit get Text '[0' to '10]' of View textview of Window latin.txt \
		| grep result | od -An -tx1 | tr -d ' \n' \
		| sed 's/.*226e61\(.*\)7665.*/\1/'
}

$styledEdit $file > /dev/null 2>&1 &
team=$!
sleep 4

failed=0
opened=$(text)
echo "opened as ISO-8859-2: na <$opened> ve"
[ "$opened" = c48f ] || failed=1

$window_message StyledEdit latin.txt MFrl encoding=string:ISO-8859-1
sleep 2
west=$(text)
echo "after \"ISO West European\": na <$west> ve (expected: c3af)"
[ "$west" = c3af ] || failed=1

$window_message StyledEdit latin.txt MFrl encoding=string:ISO-8859-2
sleep 2
east=$(text)
echo "after \"ISO East European\": na <$east> ve (expected: c48f)"
[ "$east" = c48f ] || failed=1

kill $team 2> /dev/null
rm -rf $dir

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

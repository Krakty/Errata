#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #9189: a font size that is not in Terminal's list of sizes is added
# to the "Font size" menu and marked, but only if a larger size was in the
# list. With a size above the largest one (36) the menu had no entry for the
# size in use and nothing marked.
#
# Runs in the guest. Saves the Terminal settings, sets the font size to 48
# and to 15, starts the given Terminal each time and asks the "Font size"
# menu of its window for the marked item with hey. Restores the settings.
#
# Usage: large_font_size_menu_test.sh [Terminal path [font family [style]]]

terminal="${1:-/boot/system/apps/Terminal}"
family="${2:-Noto Sans Mono}"
style="${3:-Regular}"
settings=/boot/home/config/settings/Terminal/Default
saved=/tmp/large_font_size_menu_test.saved

mkdir -p "$(dirname "$settings")"
rm -f "$saved"
[ -f "$settings" ] && cp "$settings" "$saved"

# $1: font size, $2: expected index of its menu item
check()
{
	# without a family and style that exist, Terminal falls back to the
	# default fixed font and its size
	{
		[ -f "$saved" ] && grep -v '^"Half Font ' "$saved"
		echo "\"Half Font Family\" , \"$family\""
		echo "\"Half Font Style\" , \"$style\""
		echo "\"Half Font Size\" , \"$1\""
	} > "$settings"

	"$terminal" -t font-size-test /bin/sh -c "sleep 60" > /dev/null 2>&1 &
	team=$!
	window=
	for i in $(seq 20); do
		sleep 1
		hey -o $team get Title of Window 0 2> /dev/null | grep -q font-size-test \
			&& window=1 && break
	done
	if [ -z "$window" ]; then
		echo "size $1: no Terminal window"
		kill -9 $team 2> /dev/null
		return 1
	fi

	label=$(hey -o $team get Label of MenuItem "$2" of Menu "Font size" \
		of Menu "Settings" of MenuBar of Window 0 2>&1)
	marked=$(hey -o $team get Mark of MenuItem "$2" of Menu "Font size" \
		of Menu "Settings" of MenuBar of Window 0 2>&1)
	kill -9 $team 2> /dev/null
	wait $team 2> /dev/null

	if [ "$label" = "$1" ] && [ "$marked" = "true" ]; then
		echo "size $1: item $2 is \"$label\", marked"
		return 0
	fi
	echo "size $1: item $2 is \"$label\", marked: $marked"
	return 1
}

status=0
# sizes in the menu: 8 9 10 11 12 14 16 18 20 22 24 28 32 36, then a
# separator, "Increase" and "Decrease"
check 15 6 || status=1
check 48 14 || status=1

if [ -f "$saved" ]; then
	cp "$saved" "$settings"
	rm -f "$saved"
else
	rm -f "$settings"
fi

if [ $status -eq 0 ]; then
	echo PASS
else
	echo FAIL
fi
exit $status

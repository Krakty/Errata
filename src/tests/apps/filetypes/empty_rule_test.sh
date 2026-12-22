#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #9539: FileTypes did not let the user remove the recognition
# rule of a type. Clearing the "Rule" text field and pressing Enter showed
# "Recognition rule is not valid: Sniffer pattern error: unterminated rule"
# and the rule stayed.
#
# The test installs a type with a rule, opens FileTypes on it, empties the
# rule field and sends the field's message, as pressing Enter does. hey
# cannot set an empty string, so the field is set to blanks, which is
# empty for a rule as well (and what a user may leave behind). The rule
# must be gone and no alert shown. A valid rule entered the same way must
# still be stored, and an invalid one rejected.
#
# Needs mime_rule_tool built for the guest in the current directory and a
# running desktop (FileTypes, hey).
#
# Usage: empty_rule_test.sh [FileTypes binary]
filetypes=${1:-/boot/system/preferences/FileTypes}
type=application/x-vnd.renkuos-test9539
tool=./mime_rule_tool
failures=0

check() {
	local what=$1 got=$2 want=$3
	if [ "$got" = "$want" ]; then
		echo "ok   $what: \"$got\""
	else
		echo "FAIL $what: \"$got\", expected \"$want\""
		failures=$((failures + 1))
	fi
}

windows() {
	hey -o FileTypes count Window 2>/dev/null | tr -d '\r'
}

enter_rule() {
	hey FileTypes set Value of View rule of Window FileTypes to "$1" \
		> /dev/null
	# in the background: an alert blocks the window, and with it the reply
	(hey FileTypes rule of Window FileTypes > /dev/null 2>&1 &)
	sleep 2
}

alerts() {
	# an alert is a window more than FileTypes had after it started
	echo $(($(windows) - base))
}

close_alerts() {
	# The alert runs modal and blocks the FileTypes window, but its own
	# window still takes scripting; quitting it ends the alert.
	local i
	for i in 1 2 3; do
		[ "$(alerts)" -gt 0 ] || return
		hey FileTypes quit Window $(($(windows) - 1)) > /dev/null 2>&1
		sleep 1
	done
}

hey FileTypes quit > /dev/null 2>&1
sleep 1
$tool delete $type > /dev/null 2>&1
$tool install $type "0.5 ('RENKU')" || exit 2
check "rule before" "$($tool rule $type)" "0.5 ('RENKU')"

"$filetypes" -type $type &
for i in $(seq 20); do
	hey -o FileTypes get Title of Window FileTypes 2>/dev/null \
		| grep -q FileTypes && break
	sleep 0.5
done
sleep 1
base=$(windows)

enter_rule "  "
check "alerts after clearing the rule" "$(alerts)" 0
close_alerts
check "rule after clearing it" "$($tool rule $type)" ""

enter_rule "0.6 ('HAIKU')"
check "alerts after a valid rule" "$(alerts)" 0
check "rule after a valid rule" "$($tool rule $type)" "0.6 ('HAIKU')"
close_alerts

enter_rule "0.6 ('HAIKU"
check "alerts after an invalid rule" "$(alerts)" 1
close_alerts
check "rule after an invalid rule" "$($tool rule $type)" "0.6 ('HAIKU')"

hey FileTypes quit > /dev/null 2>&1
$tool delete $type > /dev/null 2>&1
echo "$failures failure(s)"
[ $failures -eq 0 ]

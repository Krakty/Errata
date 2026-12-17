#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19314: applying a mode in the Screen preferences rewrote
# ~/config/settings/kernel/drivers/vesa with only the "mode" line, dropping
# every other setting, and did so even when the file was read-only.
#
# Drives the real Screen preferences: Apply, Keep, quit. It presses the
# buttons with window_message (src/tests/misc), which must be in the current
# directory. Runs on the desktop of a test guest (it changes the vesa settings
# file and restores it).
#
# Usage: [SCREEN=<Screen binary>] vesa_settings_test.sh
screen=${SCREEN:-/boot/system/preferences/Screen}
settings=/boot/home/config/settings/kernel/drivers/vesa
backup=/boot/home/vesa_settings_test.backup
failures=0

fail() {
	echo "FAIL $*"
	failures=$((failures + 1))
}

wait_for() {
	# wait_for <seconds> <command...>
	local limit=$1
	shift
	for _ in $(seq $((limit * 5))); do
		"$@" > /dev/null 2>&1 && return 0
		sleep 0.2
	done
	return 1
}

screen_window() {
	hey Screen get Title of Window "$1" | grep -q "$1"
}

# Apply the current mode, keep it, and quit; answer a warning with OK.
apply_and_quit() {
	"$screen" &
	if ! wait_for 20 screen_window Screen; then
		fail "Screen did not open"
		return
	fi
	sleep 1
	./window_message Screen Screen bapl > /dev/null
	if wait_for 10 screen_window "Confirm changes"; then
		./window_message Screen "Confirm changes" ALTB which=1 > /dev/null
	else
		fail "no \"Confirm changes\" window after Apply"
	fi
	sleep 1
	# Quit through the window, as its close button does: the application
	# thread stays free to answer the scripting of a warning alert.
	./window_message Screen Screen _QRQ > /dev/null &
	if wait_for 5 screen_window Warning; then
		echo "     Screen showed a warning (the file is read-only)"
		./window_message Screen Warning ALTB which=0 > /dev/null
	fi
	if ! wait_for 10 sh -c '! hey Screen get Name > /dev/null 2>&1'; then
		fail "Screen did not quit"
		kill "$(pidof Screen)" 2>/dev/null
	fi
}

mkdir -p "$(dirname $settings)"
[ -e "$settings" ] && cp -p "$settings" "$backup"

# 1. Other settings survive, the mode line is updated.
printf 'bios_patching true\nmode 640 480 8\n# keep this comment\n' \
	> "$settings"
chmod 644 "$settings"
apply_and_quit
echo "     after apply: $(tr '\n' '|' < "$settings")"
grep -qx 'bios_patching true' "$settings" \
	&& echo "ok   bios_patching kept" || fail "bios_patching was dropped"
grep -qx '# keep this comment' "$settings" \
	&& echo "ok   comment kept" || fail "comment was dropped"
[ "$(grep -c '^mode ' "$settings")" = 1 ] \
	&& ! grep -qx 'mode 640 480 8' "$settings" \
	&& echo "ok   one updated mode line" || fail "mode line not updated"

# 2. A read-only file is left alone.
printf 'bios_patching true\nmode 640 480 8\n' > "$settings"
chmod 444 "$settings"
before=$(md5sum < "$settings")
apply_and_quit
[ "$(md5sum < "$settings")" = "$before" ] \
	&& echo "ok   read-only file unchanged" \
	|| fail "read-only file was rewritten: $(tr '\n' '|' < "$settings")"

# 3. Without a file, one with the mode line is created.
chmod 644 "$settings"
rm -f "$settings"
apply_and_quit
grep -q '^mode [0-9]* [0-9]* [0-9]*$' "$settings" 2>/dev/null \
	&& echo "ok   new file has a mode line" || fail "no new mode file"

rm -f "$settings"
[ -e "$backup" ] && mv "$backup" "$settings"
echo "$failures failure(s)"
[ $failures -eq 0 ]

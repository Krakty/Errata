#!/bin/sh
#
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Ticket #18459: unchecking "Turn off screen" in the ScreenSaver preferences
# was not saved: every other control of the "General" tab saves the settings
# when it changes, the "Turn off screen" check box did not. The input_server
# and screen_blanker go by the saved settings, so the screen still turned off
# while the preferences stayed open (it was only saved when they were quit).
#
# The test starts the preferences, unchecks the box and sends its message to
# the "General" view as a click does, then reads the saved time flags while
# the preferences are still running. The ENABLE_DPMS_* bits (0x0e) must be
# gone; checking the box again must bring them back.
#
# usage: turn_off_checkbox_test.sh [ScreenSaver binary]
# Run it in a desktop session; it needs "hey" and "message". The settings are
# restored afterwards.

prefs=${1:-/boot/system/preferences/ScreenSaver}
settings=/boot/home/config/settings/ScreenSaver_settings
backup=/boot/home/config/settings/ScreenSaver_settings.turn_off_test

hey ScreenSaver quit > /dev/null 2>&1
[ -f "$settings" ] && cp "$settings" "$backup"
rm -f "$settings"
trap 'hey ScreenSaver quit > /dev/null 2>&1; sleep 1; rm -f "$settings";
	[ -f "$backup" ] && mv "$backup" "$settings"' EXIT

flags()
{
	message "$settings" | sed -n 's/.*timeflags = int32(0x\([0-9a-f]*\).*/\1/p'
}

"$prefs" > /dev/null 2>&1 &
sleep 3
dpms=$(hey ScreenSaver get Value of View TurnOffScreenCheckBox of Window 0 \
	| sed -n 's/.*"result" (B_INT32_TYPE) : \([0-9]*\).*/\1/p')
echo "check box at start: $dpms, saved flags 0x$(flags)"
if [ "$dpms" != 1 ]; then
	echo "SKIP: \"Turn off screen\" is not checked by default (no DPMS?)"
	exit 2
fi

click()
{
	hey ScreenSaver set Value of View TurnOffScreenCheckBox of Window 0 \
		to $1 > /dev/null
	hey ScreenSaver TUOF of View General of Window 0 > /dev/null
	sleep 1
}

failures=0

click 0
f=$(flags)
echo "unchecked: saved flags 0x$f"
if [ $((0x$f & 0x0e)) -ne 0 ]; then
	echo "FAIL: turning the screen off is still enabled in the settings"
	failures=$((failures + 1))
fi

click 1
f=$(flags)
echo "checked again: saved flags 0x$f"
if [ $((0x$f & 0x0e)) -eq 0 ]; then
	echo "FAIL: turning the screen off is not enabled in the settings"
	failures=$((failures + 1))
fi

echo "$failures failures"
[ $failures -eq 0 ]

#!/bin/bash
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #16339: when an application crashed while the shutdown asked
# it to quit and the user chose "Save report" in the debug_server alert, the
# shutdown stopped, and the report was written by a Debugger that the
# shutdown could ask to quit too.
#
# Runs on the desktop of a test guest and REBOOTS it when the fix works.
#   shutdown_crash_report_test.sh run    starts crash_on_quit, "shutdown -r",
#                                        picks "Save report" in the alert;
#                                        prints FAIL if the system is still up
#                                        30 s later
#   shutdown_crash_report_test.sh check  after the reboot: PASS if the system
#                                        rebooted and the report was written
# crash_on_quit and window_message (src/tests/misc) must be in the current
# directory.
marker=/boot/home/shutdown_crash_report_test.started
kActionSaveReportTeam=3		# src/servers/debug/DebugWindow.h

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

alert_open() {
	hey debug_server get Title of Window "Crashed program" 2>&1 \
		| grep -q "Crashed program"
}

reports() {
	ls /boot/home/Desktop/crash_on_quit-*-debug-*.report 2>/dev/null
}

case $1 in
	run)
		rm -f /boot/home/Desktop/crash_on_quit-*-debug-*.report
		./crash_on_quit &
		sleep 2
		date +%s > "$marker"
		shutdown -r &
		if ! wait_for 30 alert_open; then
			echo "FAIL no debug_server alert for crash_on_quit"
			exit 1
		fi
		./window_message debug_server "Crashed program" \
			$kActionSaveReportTeam > /dev/null
		./window_message debug_server "Crashed program" _QRQ > /dev/null
		sleep 30
		rm -f "$marker"
		echo "FAIL the system is still up 30 s after \"Save report\":" \
			"the shutdown stopped"
		echo "reports: $(reports | wc -l)"
		exit 1
		;;
	check)
		if [ ! -f "$marker" ]; then
			echo "FAIL no marker: \"run\" did not start or the system did" \
				"not reboot"
			exit 1
		fi
		rm -f "$marker"
		if [ -z "$(reports)" ]; then
			echo "FAIL the system rebooted, but no report was written"
			exit 1
		fi
		echo "PASS the system rebooted and the report was written:"
		reports
		head -3 "$(reports | head -1)"
		exit 0
		;;
	*)
		echo "usage: $0 run|check" >&2
		exit 2
		;;
esac

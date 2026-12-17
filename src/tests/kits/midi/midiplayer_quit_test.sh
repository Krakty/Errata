#!/bin/bash
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #14931: MidiPlayer crashed when it was quit while playing.
# The test starts MidiPlayer with a busy MIDI file, lets it play for 0.3 to
# 3 seconds, quits it, and repeats. A crash is caught by the debug_server,
# which is told to save a report for MidiPlayer instead of showing its
# alert.
#
# midiplayer_quit_test.sh FILE.mid [ROUNDS] [LIBDIR]
#   LIBDIR is put in front of LIBRARY_PATH, to test a libmidi2.so.

midi=$1
rounds=${2:-20}
libdir=$3
if [ ! -f "$midi" ]; then
	echo "usage: $0 FILE.mid [ROUNDS] [LIBDIR]"
	exit 2
fi

settingsDir=$HOME/config/settings/system/debug_server
settings=$settingsDir/settings
mkdir -p "$settingsDir"
[ -f "$settings" ] && cp "$settings" "$settings.midiplayer_quit_test"
cat > "$settings" << EOF
executable_actions {
	MidiPlayer report
}
EOF

restore()
{
	if [ -f "$settings.midiplayer_quit_test" ]; then
		mv "$settings.midiplayer_quit_test" "$settings"
	else
		rm -f "$settings"
	fi
}
trap restore EXIT

if pidof MidiPlayer > /dev/null; then
	echo "setup failed: MidiPlayer is already running"
	exit 2
fi

reports()
{
	ls "$HOME"/Desktop/MidiPlayer-*-debug-*.report 2> /dev/null | wc -l
}

before=$(reports)
crashes=0
hangs=0
for round in $(seq 1 "$rounds"); do
	if [ -n "$libdir" ]; then
		LIBRARY_PATH=$libdir:${LIBRARY_PATH:-/boot/system/lib} \
			/boot/system/apps/MidiPlayer "$midi" > /dev/null 2>&1 \
			< /dev/null &
	else
		/boot/system/apps/MidiPlayer "$midi" > /dev/null 2>&1 < /dev/null &
	fi
	player=$!
	started=0
	for i in $(seq 1 20); do
		hey MidiPlayer get Title of Window 0 2> /dev/null | grep -q result \
			&& { started=1; break; }
		kill -0 $player 2> /dev/null || break
		sleep 0.2
	done
	if [ $started = 0 ]; then
		echo "setup failed: MidiPlayer did not start (round $round)"
		exit 2
	fi
	# quit after 0.3 to 3 seconds: the crash depends on the timing
	delay=$((RANDOM % 28 + 3))
	sleep $((delay / 10)).$((delay % 10))
	timeout 20 hey MidiPlayer quit > /dev/null 2>&1
	for i in $(seq 1 20); do
		kill -0 $player 2> /dev/null || break
		sleep 0.5
	done
	if kill -0 $player 2> /dev/null; then
		echo "round $round: MidiPlayer did not quit"
		hangs=$((hangs + 1))
		kill -9 $player
		sleep 1
	fi
	wait $player 2> /dev/null
	now=$(reports)
	if [ "$now" -gt "$before" ]; then
		echo "round $round: MidiPlayer crashed:"
		report=$(ls -t "$HOME"/Desktop/MidiPlayer-*-debug-*.report | head -1)
		grep -A1 "state: Exception" "$report" | sed 's/^/	/'
		grep -m4 "^		0x" "$report" | sed 's/^/	/'
		crashes=$((crashes + 1))
		before=$now
	fi
done

echo "$rounds rounds, $crashes crashes, $hangs hangs"
if [ $crashes -gt 0 ] || [ $hangs -gt 0 ]; then
	echo "FAIL"
	exit 1
fi
echo "PASS"

#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Ticket #15364: hey waited forever for a window that never answers (a
# window that was created but never shown does not run its message loop).
#
# Usage: hey_hidden_window_test.sh <hey> <HeyHiddenWindowApp>
# Passes if hey gives up on the hidden window within 60 seconds and still
# answers for the shown window.

hey=${1:-hey}
app=${2:-./HeyHiddenWindowApp}

"$app" > /dev/null 2>&1 &
team=$!
sleep 3

status=0

title=$(timeout 60 "$hey" -o $team get Title of Window 0)
echo "shown window: \"$title\""
if [ "$title" != "Shown window" ]; then
	echo "FAIL: no title for the shown window"
	status=1
fi

start=$(date +%s)
timeout 60 "$hey" -o $team get Title of Window 1
result=$?
elapsed=$(( $(date +%s) - start ))
echo "hidden window: hey exited with $result after $elapsed s"
if [ $result -eq 124 ]; then
	echo "FAIL: hey still waiting for the hidden window after 60 s"
	status=1
elif [ $result -eq 0 ]; then
	echo "FAIL: hey reported success for the hidden window"
	status=1
fi

kill $team 2> /dev/null

if [ $status -eq 0 ]; then
	echo PASS
fi
exit $status

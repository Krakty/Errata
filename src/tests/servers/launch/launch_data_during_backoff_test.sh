#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A request for the launch data of a job must not launch a job that the
# launch_daemon is holding back.
#
# Tracker is a service that is launched "on initial_volumes_mounted", an
# event that stays triggered for good. When it keeps exiting, the
# launch_daemon launches it again after longer and longer delays (1, 2,
# 4 ... seconds). A program that makes a BMessenger for Tracker's
# signature asks the launch_daemon for its launch data; that must be
# answered with "not there" while Tracker waits for its next launch, and
# must not launch it: a client that polls would otherwise undo the delays.
#
# The test kills Tracker four times, each time as soon as it is back. The
# first kill ends a Tracker that has run for a while, which does not count;
# after the fourth the next launch is 4 seconds away. It asks for a
# messenger half a second after the last kill, and looks whether Tracker
# is running a second later. It must not be, the messenger must be
# invalid, and Tracker must be back by itself within 20 seconds. If the
# machine is so slow that 3 seconds have passed by then, a running Tracker
# proves nothing, and the test says so (exit status 2).
#
# Runs in a desktop session, as the user of the session. It leaves Tracker
# running, with its delay for the next exit raised; that wears off when
# Tracker has run for 30 seconds.
#
# usage: launch_data_during_backoff_test.sh <on_demand_concurrent_requests_test>

client=$1
signature=application/x-vnd.Be-TRAK
if [ ! -x "$client" ]; then
	echo "usage: $0 <path of on_demand_concurrent_requests_test>"
	exit 2
fi

wait_for_tracker()
{
	# $1: seconds
	i=0
	while [ $i -lt $(($1 * 5)) ]; do
		pidof Tracker > /dev/null && return 0
		sleep 0.2
		i=$((i + 1))
	done
	return 1
}

if ! wait_for_tracker 30; then
	echo "setup failed: Tracker is not running"
	exit 2
fi

for round in 1 2 3 4; do
	kill -9 $(pidof Tracker)
	killed=$(date +%s%N)
	if [ $round -lt 4 ]; then
		sleep 0.3
		if ! wait_for_tracker 20; then
			echo "setup failed: Tracker did not come back after kill $round"
			exit 2
		fi
		echo "kill $round: Tracker is back"
	fi
done

# the next launch is 4 seconds away now
sleep 0.5
if pidof Tracker > /dev/null; then
	echo "setup failed: Tracker is running 0.5 s after the last kill"
	exit 2
fi

failed=0
reply=$("$client" client $signature < /dev/null)
echo "$reply"
if echo "$reply" | grep -q INVALID; then
	echo "PASS: no messenger for Tracker while it is held back"
else
	echo "FAIL: a messenger for Tracker while it is held back"
	failed=1
fi

sleep 1
running=no
pidof Tracker > /dev/null && running=yes
elapsed=$(( ($(date +%s%N) - killed) / 1000000 ))
if [ $running = no ]; then
	echo "PASS: Tracker is still held back after the request ($elapsed ms" \
		"after the kill)"
elif [ $elapsed -ge 3000 ]; then
	echo "INCONCLUSIVE: Tracker is running, but $elapsed ms after the kill:" \
		"too slow to tell who launched it"
	exit 2
else
	echo "FAIL: Tracker is running $elapsed ms after it was killed: the" \
		"request has launched it"
	failed=1
fi

if wait_for_tracker 20; then
	echo "PASS: Tracker is back by itself"
else
	echo "FAIL: Tracker did not come back within 20 s"
	failed=1
fi

if [ $failed != 0 ]; then
	echo "FAILED"
	exit 1
fi
echo "PASSED"

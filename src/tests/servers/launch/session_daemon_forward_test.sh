#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The system launch_daemon passes the requests for the list of targets,
# the list of jobs and the log on to the user launch_daemon. It waited
# for the answer on its looper thread, for up to 5 seconds per request,
# and answered nothing else in that time: not the requests for its own
# jobs, and not B_GET_LAUNCH_DATA, which every BRoster and every
# BMessenger made from a signature needs.
#
# Stops the user launch_daemon, sends three requests for the list of
# jobs, and checks that the roster answers at once meanwhile (a BRoster
# asks the system launch_daemon for the registrar), that the three
# requests fail together after one timeout, not one after the other,
# and that the list is complete again once the user launch_daemon
# continues.
#
# Run it in a desktop session of a test system.

user=$(ps | grep "launch_daemon user" | grep -v grep | awk '{print $(NF-3)}')
if [ -z "$user" ]; then
	echo "FAIL: no user launch_daemon is running"
	exit 1
fi

before=$(timeout 30 launch_roster list | wc -l)
if [ "$before" -lt 2 ]; then
	echo "FAIL: no job list before the test"
	exit 1
fi

result=0
kill -STOP "$user"

start=$(date +%s)
pids=
for i in 1 2 3; do
	timeout 60 launch_roster list > /dev/null 2>&1 &
	pids="$pids $!"
done
sleep 1

timeout 30 roster > /dev/null 2>&1
status=$?
elapsed=$(($(date +%s) - start))
if [ $status -ne 0 ]; then
	echo "FAIL: roster failed ($status) after $elapsed s while the user" \
		"launch_daemon doesn't answer"
	result=1
elif [ $elapsed -gt 3 ]; then
	echo "FAIL: the roster took $elapsed s to answer while the system" \
		"launch_daemon waited for the user launch_daemon"
	result=1
else
	echo "ok: the roster answered within $elapsed s"
fi

failed=0
for pid in $pids; do
	wait $pid || failed=$((failed + 1))
done
elapsed=$(($(date +%s) - start))
if [ $failed -ne 3 ]; then
	echo "FAIL: $failed of 3 launch_roster list failed without the user" \
		"launch_daemon"
	result=1
elif [ $elapsed -gt 9 ]; then
	echo "FAIL: the three launch_roster list took $elapsed s to fail"
	result=1
else
	echo "ok: the three launch_roster list failed after $elapsed s"
fi

kill -CONT "$user"
sleep 2

after=$(timeout 30 launch_roster list | wc -l)
if [ "$after" -eq "$before" ]; then
	echo "ok: $after lines of jobs again"
else
	echo "FAIL: $after lines of jobs after the test, $before before"
	result=1
fi

[ $result -eq 0 ] && echo PASS
exit $result

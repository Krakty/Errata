#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The system launch_daemon passes the requests for the list of targets,
# the list of jobs and the log on to the user launch_daemon, and waits
# for the answer on its looper thread. It waited without a timeout: a
# user launch_daemon that didn't answer blocked the system launch_daemon,
# and with it every team that looks up a server.
#
# Stops the user launch_daemon, and checks that "launch_roster list"
# fails within 20 seconds instead of blocking, that the roster (which
# needs the system launch_daemon to find the registrar) still answers,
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

timeout 20 launch_roster list > /dev/null 2>&1
status=$?
if [ $status -eq 124 ]; then
	echo "FAIL: launch_roster list blocks while the user launch_daemon" \
		"doesn't answer"
	result=1
elif [ $status -eq 0 ]; then
	echo "FAIL: launch_roster list succeeded without the user launch_daemon"
	result=1
else
	echo "ok: launch_roster list failed instead of blocking"
fi

if timeout 10 roster > /dev/null 2>&1; then
	echo "ok: the roster still answers"
else
	echo "FAIL: the roster doesn't answer"
	result=1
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

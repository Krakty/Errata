#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The launch_daemons asked the registrar on their looper threads whether
# the system is shutting down, before they launched a service again, and
# waited for the answer without a timeout. A registrar that doesn't
# answer blocked the looper of the user launch_daemon, and with it every
# request for one of its jobs, among them the app_server, Tracker and
# Deskbar (and so every BMessenger made from one of their signatures).
# The system launch_daemon then waited for the user launch_daemon in
# turn, whenever it passed a request on to it.
#
# The test kills Deskbar twice, so that its restart is delayed by a
# second, and stops the registrar (SIGSTOP) before that restart is due.
# Both launch_daemons must still answer then, and Deskbar must run again
# once the registrar continues.
#
# Run it in a desktop session of a test system, at least 30 seconds after
# Deskbar was last restarted.

team_of() { ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'; }

# wait_new <pattern> <old team> <seconds>: until a different team matches
wait_new()
{
	i=0
	while [ $i -lt $(($3 * 10)) ]; do
		n=$(team_of "$1")
		if [ -n "$n" ] && [ "$n" != "$2" ]; then echo $n; return 0; fi
		sleep 0.1; i=$((i + 1))
	done
	return 1
}

registrar=$(team_of servers/registrar)
deskbar=$(team_of /system/Deskbar)
if [ -z "$registrar" ] || [ -z "$deskbar" ]; then
	echo "FAIL: the registrar and Deskbar must be running"
	exit 1
fi

kill -9 $deskbar
deskbar=$(wait_new /system/Deskbar $deskbar 60)
if [ -z "$deskbar" ]; then
	echo "FAIL: Deskbar was not restarted"
	exit 1
fi
sleep 2
# This one is launched again after 1 second. The user launch_daemon must
# know of its end before the registrar is stopped.
kill -9 $deskbar
sleep 0.5
kill -STOP $registrar
sleep 4

result=0
timeout 10 launch_roster info x-vnd.be-tskb > /dev/null 2>&1
status=$?
if [ $status -eq 0 ]; then
	echo "ok: the user launch_daemon answers while the registrar doesn't"
else
	echo "FAIL: the user launch_daemon doesn't answer while the registrar" \
		"doesn't (launch_roster info: $status)"
	result=1
fi
timeout 20 launch_roster list > /dev/null 2>&1
status=$?
if [ $status -eq 0 ]; then
	echo "ok: the system launch_daemon gets the jobs of the user" \
		"launch_daemon while the registrar doesn't answer"
else
	echo "FAIL: launch_roster list failed while the registrar doesn't" \
		"answer ($status)"
	result=1
fi

kill -CONT $registrar

if wait_new /system/Deskbar $deskbar 60 > /dev/null; then
	echo "ok: Deskbar was restarted"
else
	echo "FAIL: Deskbar was not restarted"
	result=1
fi
if timeout 30 launch_roster info x-vnd.be-tskb > /dev/null 2>&1; then
	echo "ok: the user launch_daemon answers afterwards"
else
	echo "FAIL: the user launch_daemon doesn't answer afterwards"
	result=1
fi

[ $result -eq 0 ] && echo PASS
exit $result

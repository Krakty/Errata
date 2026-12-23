#!/bin/sh
# SPDX-License-Identifier: MIT
# Deskbar crashed in TBarApp::_CacheTeamIcon() when an application started
# while the app_server was being restarted: the bitmap for the team's icon
# could not be created then, and the icon was written to it anyway.
#
# Runs in the guest. Starts and kills two applications all the time, kills
# the app_server again and again (the launch_daemon restarts it), and passes
# if the Deskbar team is the same one at the end, is not stopped in the
# debugger, and still answers.
#
# Usage: team_icon_app_server_restart_test.sh [<app_server kills>]
# Kills the app_server: run it on a test system with a display only.

kills="${1:-20}"

team_of()
{
	ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'
}

deskbar=$(team_of /system/Deskbar)
if [ -z "$deskbar" ]; then
	echo "FAIL: Deskbar is not running"
	exit 1
fi

stop=/tmp/team_icon_test_stop.$$
rm -f $stop
(
	while [ ! -e $stop ]; do
		/system/apps/DeskCalc &
		p=$!
		sleep 0.4
		/system/apps/StyledEdit &
		q=$!
		sleep 0.4
		kill -9 $p
		sleep 0.3
		kill -9 $q
		sleep 0.2
	done
) > /dev/null 2>&1 &

i=1
while [ $i -le $kills ]; do
	sleep $((4 + i % 4))
	server=$(team_of servers/app_server)
	[ -n "$server" ] && kill -9 $server
	now=$(team_of /system/Deskbar)
	if [ "$now" != "$deskbar" ]; then
		echo "after $((i - 1)) kills: Deskbar is team '$now', was $deskbar"
		break
	fi
	i=$((i + 1))
done

touch $stop
sleep 15
rm -f $stop

now=$(team_of /system/Deskbar)
if [ "$now" != "$deskbar" ]; then
	echo "FAIL: Deskbar was restarted (team $deskbar, now '$now')"
	exit 1
fi

# a team that waits in the debugger has a thread in the "debugged" state
if ps $deskbar | grep -q "debugged\|(debug"; then
	ps $deskbar
	echo "FAIL: Deskbar (team $deskbar) is stopped in the debugger"
	exit 1
fi

if ! timeout 20 hey Deskbar count Window > /dev/null 2>&1; then
	echo "FAIL: Deskbar (team $deskbar) does not answer"
	exit 1
fi

echo "PASS: Deskbar (team $deskbar) survived $kills app_server restarts"
exit 0

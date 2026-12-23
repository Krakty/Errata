#!/bin/sh
# SPDX-License-Identifier: MIT
# Deskbar crashed in TBarApp::_CacheTeamIcon() when an application started
# while the app_server was being restarted: the bitmap for the team's icon
# could not be created then, and the icon was written to it anyway.
#
# With that fixed, Deskbar moved itself out of the screen instead: the new
# team's entry has the window sized and placed by the frame of the screen,
# and there is no screen to ask either. The empty frame it got put the
# window left of the screen (BRect(-134, 0, 0, 131) on a 1280 pixel wide
# screen), where it stayed.
#
# The view around the application list is sized by the screen as well, and
# got a negative height: the Deskbar was there, with an empty space where
# the applications should be listed.
#
# Runs in the guest. Starts and kills two applications all the time, kills
# the app_server again and again (the launch_daemon restarts it), and passes
# if the Deskbar team is the same one at the end, is not stopped in the
# debugger, still answers, its window is where it was, and the view with
# the application list has a height.
#
# Usage: team_icon_app_server_restart_test.sh [<app_server kills>]
# Kills the app_server: run it on a test system with a display only.

kills="${1:-20}"

team_of()
{
	ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'
}

# the left and top of the Deskbar window's frame, as "left top"
bar_place()
{
	timeout 20 hey Deskbar get Frame of Window Deskbar 2>&1 \
		| sed -n 's/.*BRect(\([-0-9.]*\), *\([-0-9.]*\),.*/\1 \2/p' | head -1
}

deskbar=$(team_of /system/Deskbar)
if [ -z "$deskbar" ]; then
	echo "FAIL: Deskbar is not running"
	exit 1
fi
place=$(bar_place)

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

# check_bar <when>: the window is where it was, and the view that scrolls
# the application list has a height
check_bar()
{
	now=$(bar_place)
	if [ -z "$place" ] || [ "$now" != "$place" ]; then
		echo "FAIL: $1: the Deskbar window moved from ($place) to ($now)"
		exit 1
	fi

	list=$(timeout 20 hey Deskbar get Frame of View "inline scroll view" \
			of Window Deskbar 2>&1 \
		| sed -n 's/.*BRect([-0-9.]*, *\([-0-9.]*\), *[-0-9.]*, *\([-0-9.]*\)).*/\1 \2/p' \
		| head -1)
	if ! echo "$list" | awk '{ exit !(NF == 2 && $2 > $1) }'; then
		echo "FAIL: $1: the application list has no height (top and" \
			"bottom: $list)"
		exit 1
	fi
}

check_bar "after $kills app_server restarts"

# Two applications that start while the app_server is away and stay: the
# launch_daemon delays the second restart.
sleep 35
kill -9 $(team_of servers/app_server)
sleep 3
kill -9 $(team_of servers/app_server)
/system/apps/DeskCalc > /dev/null 2>&1 &
calc=$!
sleep 0.3
/system/apps/StyledEdit > /dev/null 2>&1 &
edit=$!
sleep 30
if [ "$(team_of /system/Deskbar)" != "$deskbar" ]; then
	echo "FAIL: Deskbar was restarted (team $deskbar)"
	exit 1
fi
check_bar "with applications started during a restart"
kill -9 $calc $edit 2> /dev/null
wait $calc $edit 2> /dev/null

echo "PASS: Deskbar (team $deskbar) survived $kills app_server restarts"
exit 0

#!/bin/sh
# SPDX-License-Identifier: MIT
# A team that starts while the app_server is being restarted gets its entry
# in the Deskbar, but:
#
# - The Deskbar window was not resized for it. That is asked of the
#   app_server, and there was none; the window is created again in the new
#   app_server with the size it had. The new entry was outside of it.
#
# - The team's icon could not be created. Deskbar tries again every two
#   seconds, but the timer for that was a BMessageRunner, and message
#   runners are run by the registrar: if the registrar was not there when
#   the timer was set, or was restarted before it fired, the message never
#   came, Deskbar went on believing that a try was under way, and never
#   tried again. The entry kept an empty icon.
#
# Runs in the guest. Kills the app_server until the launch_daemon delays
# its restart by four seconds, and starts an application during that time.
# With "registrar" the registrar is killed a second later as well. When
# everything is back, the Deskbar window has to be as high as its entries
# need, as it is when the same application is started with nothing killed.
# The script cannot see the icon: with "keep" the application is left
# running at the end, for a look at the screen.
#
# The application is DeskbarIdleTeam, which does not connect to the
# app_server: an application that does has the launch_daemon start the
# app_server at once, and does not get far without one.
#
# Usage: team_added_without_app_server_test.sh [registrar] [keep]
#	[<path of DeskbarIdleTeam>]
# Kills the app_server (and the registrar): run it on a test system with a
# display only. The launch_daemon must not be delaying the restart of the
# app_server already (wait a minute after an earlier test).

kill_registrar=no
keep=no
while [ "$1" = registrar ] || [ "$1" = keep ]; do
	[ "$1" = registrar ] && kill_registrar=yes
	[ "$1" = keep ] && keep=yes
	shift
done

team_of()
{
	ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'
}

# wait_team <pattern> <old team> <seconds>: until another team matches
wait_team()
{
	n=0
	while [ $n -lt $(($3 * 2)) ]; do
		now=$(team_of "$1")
		if [ -n "$now" ] && [ "$now" != "$2" ]; then
			return 0
		fi
		sleep 0.5
		n=$((n + 1))
	done
	return 1
}

# the bottom of the Deskbar window's frame
bar_bottom()
{
	timeout 20 hey Deskbar get Frame of Window Deskbar 2>&1 \
		| sed -n 's/.*BRect([^)]*, *\([-0-9]*\)[.0-9]*).*/\1/p' | head -1
}

entries()
{
	timeout 20 hey Deskbar count MenuItem of View ExpandoMenuBar \
			of Window Deskbar 2>&1 \
		| sed -n 's/.*"result" *(B_INT32_TYPE) *: *\([0-9-]*\).*/\1/p' \
		| head -1
}

has_entry()
{
	count=$(entries)
	index=0
	while [ $index -lt "${count:-0}" ]; do
		if timeout 20 hey Deskbar get Label of MenuItem $index of View \
				ExpandoMenuBar of Window Deskbar 2>&1 | grep -q "\"$1\""; then
			return 0
		fi
		index=$((index + 1))
	done
	return 1
}

idle="${1:-$(dirname "$0")/DeskbarIdleTeam}"
deskbar=$(team_of /system/Deskbar)
if [ -z "$deskbar" ] || [ ! -x "$idle" ] \
	|| [ -n "$(team_of DeskbarIdleTeam)" ]; then
	echo "NOT RUN: Deskbar is not running, or there is no $idle, or it runs"
	exit 2
fi

# What an entry adds to the window: the application started with nothing
# killed.
before=$(bar_bottom)
count_before=$(entries)
"$idle" > /dev/null 2>&1 &
team=$!
sleep 6
with=$(bar_bottom)
kill -9 $team
wait $team 2> /dev/null
sleep 4
if [ -z "$before" ] || [ -z "$with" ] || [ -z "$count_before" ] \
	|| [ "$with" -le "$before" ] || [ "$(bar_bottom)" != "$before" ]; then
	echo "NOT RUN: the Deskbar window does not grow with an application" \
		"(bottom $before without, $with with, $(bar_bottom) now); it has" \
		"to be expanded, with the application list shown"
	exit 2
fi
height=$((with - before))

# The launch_daemon restarts a service that keeps ending after 1, 2, 4 ...
# seconds: after the fourth kill there are four seconds without an
# app_server.
i=1
while [ $i -le 4 ]; do
	server=$(team_of servers/app_server)
	kill -9 $server
	if [ $i -lt 4 ]; then
		if ! wait_team servers/app_server $server 60; then
			echo "NOT RUN: the app_server was not restarted (kill $i)"
			exit 2
		fi
		sleep 3
	fi
	i=$((i + 1))
done
sleep 0.5
"$idle" > /dev/null 2>&1 &
team=$!
sleep 1.2
if [ -n "$(team_of servers/app_server)" ]; then
	echo "NOT RUN: the app_server is back already"
	kill -9 $team
	exit 2
fi
registrar=none
if [ $kill_registrar = yes ]; then
	registrar=$(team_of servers/registrar)
	kill -9 $registrar
fi
echo "DeskbarIdleTeam (team $team) started without an app_server;" \
	"registrar killed 1.2 s later: $kill_registrar"

if ! wait_team servers/app_server $server 120 \
	|| { [ $registrar != none ] \
		&& ! wait_team servers/registrar $registrar 120; }; then
	echo "NOT RUN: the app_server or the registrar was not restarted"
	kill -9 $team
	exit 2
fi

# The window has to fit its entries: one entry's height for each entry
# more than before (other applications may have come or gone with the
# app_server). Deskbar tries every two seconds.
tries=0
while [ $tries -lt 12 ]; do
	sleep 5
	now=$(bar_bottom)
	count=$(entries)
	expected=$((before + (${count:-0} - count_before) * height))
	if [ "$now" = "$expected" ] && has_entry DeskbarIdleTeam; then
		break
	fi
	tries=$((tries + 1))
done

if ! kill -0 $team 2> /dev/null \
	|| ! timeout 20 roster 2> /dev/null | grep -q DeskbarIdleTeam; then
	echo "NOT RUN: DeskbarIdleTeam (team $team) did not get through its" \
		"start"
	timeout 20 roster 2>&1
	kill -9 $team 2> /dev/null
	exit 2
fi

result=0
if [ "$(team_of /system/Deskbar)" != "$deskbar" ]; then
	echo "FAIL: Deskbar was restarted (team $deskbar)"
	result=1
elif ! has_entry DeskbarIdleTeam; then
	echo "FAIL: Deskbar does not list DeskbarIdleTeam"
	result=1
elif [ "$now" != "$expected" ]; then
	echo "FAIL: one minute after the app_server was restarted the Deskbar" \
		"window ends at $now with $count entries; it has to end at" \
		"$expected ($before with $count_before entries, $height for each)"
	result=1
else
	echo "ok: the Deskbar window ends at $now, with $count entries, after" \
		"$(((tries + 1) * 5)) s"
fi

if [ $keep = no ]; then
	kill -9 $team 2> /dev/null
	wait $team 2> /dev/null
fi
[ $result -eq 0 ] && echo "PASS"
exit $result

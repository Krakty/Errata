#!/bin/sh
# SPDX-License-Identifier: MIT
# Deskbar asks the roster to tell it about the applications that start and
# quit. If the registrar ends right when Deskbar starts (after Deskbar has
# registered, before it has asked), that request fails, and it has to be
# made again when there is a registrar, or Deskbar's list of applications
# would never change again.
#
# Runs in the guest. Kills the registrar again and again for a while (the
# launch_daemon restarts it; an application cannot start at all without
# one, so it is not kept away for good), kills Deskbar, and has the new
# Deskbar start during that time. Long after the registrar is left alone
# (so that the comparisons with the roster that Deskbar makes when a
# registrar has been restarted are over) an application is started and
# quit: it has to appear in the Deskbar, and to disappear from it.
#
# Whether Deskbar's first request failed in a given run cannot be seen
# from outside. WatchAfterRegistrarStartTest shows what the registrar does
# for an application in that state.
#
# Usage: team_watch_without_registrar_test.sh [<seconds to wait>]
# Kills the registrar and Deskbar: run it on a test system only.

team_of()
{
	ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'
}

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

has_entry()
{
	count=$(timeout 20 hey Deskbar count MenuItem of View ExpandoMenuBar \
			of Window Deskbar 2>&1 \
		| sed -n 's/.*"result" *(B_INT32_TYPE) *: *\([0-9-]*\).*/\1/p' \
		| head -1)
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

# wait_entry <label> <yes|no> <seconds>
wait_entry()
{
	n=0
	while [ $n -lt $3 ]; do
		if has_entry "$1"; then
			[ $2 = yes ] && return 0
		else
			[ $2 = no ] && [ -n "$count" ] && return 0
		fi
		sleep 1
		n=$((n + 1))
	done
	return 1
}

if [ -n "$(team_of apps/DeskCalc)" ]; then
	echo "NOT RUN: DeskCalc is running"
	exit 2
fi

# The registrar is killed whenever there is one.
stop=/tmp/team_watch_test_stop.$$
rm -f $stop
(
	while [ ! -e $stop ]; do
		now=$(team_of servers/registrar)
		[ -n "$now" ] && kill -9 $now
		sleep 0.1
	done
) &
killer=$!

sleep 1
deskbar=$(team_of /system/Deskbar)
kill -9 $deskbar
if ! wait_team /system/Deskbar $deskbar 40; then
	touch $stop
	echo "NOT RUN: Deskbar was not restarted within 40 s"
	exit 2
fi
# its BApplication is set up, and it has tried to watch the roster
sleep 8
echo "Deskbar (team $(team_of /system/Deskbar), was $deskbar) started" \
	"while the registrar was being killed"
touch $stop
wait $killer
rm -f $stop
registrar=none

if ! wait_team servers/registrar $registrar 120; then
	echo "NOT RUN: the registrar was not restarted"
	exit 2
fi
sleep ${1:-40}

result=0
/system/apps/DeskCalc > /dev/null 2>&1 &
calc=$!
if wait_entry DeskCalc yes 30; then
	echo "ok: DeskCalc appeared in the Deskbar"
else
	echo "FAIL: Deskbar does not show DeskCalc 30 s after it started"
	result=1
fi
kill -9 $calc
wait $calc 2> /dev/null
if [ $result -eq 0 ]; then
	if wait_entry DeskCalc no 30; then
		echo "ok: DeskCalc disappeared from the Deskbar"
	else
		echo "FAIL: Deskbar still shows DeskCalc 30 s after it ended"
		result=1
	fi
fi

[ $result -eq 0 ] && echo "PASS"
exit $result

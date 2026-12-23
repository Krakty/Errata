#!/bin/sh
# SPDX-License-Identifier: MIT
# Deskbar's list of applications after the registrar was restarted.
#
# Deskbar learns from the registrar which applications start and quit.
# Whatever happens while there is no registrar (it crashed, and is being
# restarted by the launch_daemon), or before the new registrar knows that
# Deskbar is watching, is not announced: an application that quit then
# stayed in the Deskbar for good, and one that started could be missing.
#
# Runs in the guest. Kills the registrar together with an application that
# is shown in the Deskbar, kills it and starts an application, and kills it
# together with Deskbar; after each step the labels of Deskbar's
# application list (asked with hey) have to be the applications of the
# roster that are not background applications.
#
# Usage: team_list_registrar_restart_test.sh [<rounds>]
# Kills the registrar and Deskbar: run it on a test system only.

rounds="${1:-2}"
menu='View ExpandoMenuBar of Window Deskbar'

team_of()
{
	ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'
}

deskbar_list()
{
	count=$(timeout 20 hey Deskbar count MenuItem of $menu 2>&1 \
		| sed -n 's/.*"result" *(B_INT32_TYPE) *: *\([0-9-]*\).*/\1/p' \
		| head -1)
	if [ -z "$count" ]; then
		echo "(Deskbar does not answer)"
		return
	fi
	index=0
	while [ $index -lt $count ]; do
		timeout 20 hey Deskbar get Label of MenuItem $index of $menu 2>&1 \
			| sed -n 's/.*"result" *(B_STRING_TYPE) *: *"\(.*\)".*/\1/p'
		index=$((index + 1))
	done | sort | tr '\n' ','
}

# the applications that are not B_BACKGROUND_APP (4), without Deskbar
roster_list()
{
	# (the flags are printed in hexadecimal: bit 2 is in the last digit;
	# no strtonum() or and(), which only gawk has)
	timeout 20 roster 2>&1 | awk '$1 ~ /^[0-9]+$/ {
			flags = $(NF-1)
			if (substr(flags, length(flags), 1) !~ /[4-7c-fC-F]/) {
				n = split($2, path, "/")
				if (path[n] != "Deskbar")
					print path[n]
			}
		}' | sort -u | tr '\n' ','
}

failures=0

# check <what>: the lists have to match within 40 seconds
check()
{
	tries=0
	while [ $tries -lt 8 ]; do
		sleep 5
		deskbar=$(deskbar_list)
		roster=$(roster_list)
		if [ "$deskbar" = "$roster" ] && [ -n "$roster" ]; then
			echo "ok: $1: {$deskbar}"
			return
		fi
		tries=$((tries + 1))
	done
	echo "FAIL: $1: Deskbar shows {$deskbar}, the roster has {$roster}"
	failures=$((failures + 1))
}

/system/apps/StyledEdit > /dev/null 2>&1 &
sleep 2
/system/apps/DeskCalc > /dev/null 2>&1 &
sleep 5
check "before"

round=1
while [ $round -le $rounds ]; do
	# an application quits while there is no registrar
	kill -9 $(team_of servers/registrar) $(team_of apps/DeskCalc)
	check "round $round: registrar and DeskCalc killed"

	# an application starts while there is no registrar
	kill -9 $(team_of servers/registrar)
	/system/apps/DeskCalc > /dev/null 2>&1 &
	check "round $round: registrar killed, DeskCalc started"

	# Deskbar starts while the applications register again
	kill -9 $(team_of servers/registrar) $(team_of /system/Deskbar)
	check "round $round: registrar and Deskbar killed"

	# ... and with an application gone as well
	kill -9 $(team_of servers/registrar)
	sleep 0.3
	kill -9 $(team_of /system/Deskbar) $(team_of apps/StyledEdit)
	check "round $round: registrar, then Deskbar and StyledEdit killed"
	/system/apps/StyledEdit > /dev/null 2>&1 &
	sleep 3

	round=$((round + 1))
done

kill -9 $(team_of apps/DeskCalc) $(team_of apps/StyledEdit) 2> /dev/null

if [ $failures -ne 0 ]; then
	echo "FAIL: $failures of the checks failed"
	exit 1
fi
echo "PASS"
exit 0

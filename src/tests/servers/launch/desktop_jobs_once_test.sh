#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The targets of the session wait for the app_server's desktop
# ("on desktop_available"). A restarted app_server notifies that event
# again, and the user launch_daemon then launched every job of those
# targets that was not running once more: the first boot prompt came up
# again in the middle of the session, and the user's boot script and the
# other jobs of the desktop target ran again.
#
# Kills the app_server, waits for its restart, and checks that no job of
# the session was launched again (the daylight saving time check stands
# for the jobs of the desktop target) and that the first boot prompt
# does not run, unless it did before.
#
# Run it in a desktop session of a test system, at least 30 seconds
# after the app_server was last restarted.

team_of() { ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'; }
launches() { timeout 30 launch_roster log | grep -c "Job \"$1\" launched"; }

server=$(team_of servers/app_server)
if [ -z "$server" ]; then
	echo "FAIL: no app_server"
	exit 1
fi

dstBefore=$(launches check-daylight-saving-time)
promptBefore=$(launches x-vnd.haiku-firstbootprompt)
promptRunning=$(team_of FirstBootPrompt)
if [ "$dstBefore" -lt 1 ]; then
	echo "FAIL: the desktop target has not been launched (no launch of" \
		"check-daylight-saving-time in the log)"
	exit 1
fi

kill -9 $server
i=0; new=
while [ $i -lt 600 ]; do
	new=$(team_of servers/app_server)
	[ -n "$new" ] && [ "$new" != "$server" ] && break
	new=
	sleep 0.1; i=$((i + 1))
done
if [ -z "$new" ]; then
	echo "FAIL: the app_server was not restarted"
	exit 1
fi
# the desktop is announced once the app_server has set it up
sleep 15

result=0
dstAfter=$(launches check-daylight-saving-time)
promptAfter=$(launches x-vnd.haiku-firstbootprompt)
if [ "$dstAfter" -eq "$dstBefore" ]; then
	echo "ok: the jobs of the desktop target were not launched again"
else
	echo "FAIL: check-daylight-saving-time was launched $dstAfter times," \
		"$dstBefore before the app_server was restarted"
	result=1
fi
if [ "$promptAfter" -eq "$promptBefore" ]; then
	echo "ok: the first boot prompt was not launched again"
else
	echo "FAIL: the first boot prompt was launched $promptAfter times," \
		"$promptBefore before the app_server was restarted"
	result=1
fi
if [ -z "$promptRunning" ] && [ -n "$(team_of FirstBootPrompt)" ]; then
	echo "FAIL: the first boot prompt runs after the app_server was" \
		"restarted"
	result=1
fi

[ $result -eq 0 ] && echo PASS
exit $result

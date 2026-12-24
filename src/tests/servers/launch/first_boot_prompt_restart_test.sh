#!/bin/sh
# SPDX-License-Identifier: MIT
#
# On the first boot the session shows the first boot prompt, a job of
# the user launch_daemon, and the prompt launches the desktop target
# when the user is done with it. The jobs of the session are launched
# once only: a restarted app_server announces its desktop again, and they
# are not to run again then. But a first boot prompt that was taken down
# together with the app_server was not launched again either, and the
# desktop never came.
#
# Kills the app_server while the first boot prompt is up, with "both" the
# prompt as well, right after it, and checks that a first boot prompt
# runs afterwards (once), and that the desktop comes when Enter is
# pressed in it.
#
# Run it as a job of the user launch_daemon on a first boot of a test
# system. It asks for the Enter key on the serial line ("LAUNCH: sendkey
# ret <n>"): whoever runs the system has to press it then.

mode=${1:-app_server}

team_of() { ps | grep -- "$1" | grep -v grep | head -1 | awk '{print $(NF-3)}'; }
count_of() { ps | grep -- "$1" | grep -v grep | wc -l; }
launches() { timeout 30 launch_roster log | grep -c "Job \"$1\" launched"; }

i=0
while [ $i -lt 120 ] && [ -z "$(team_of FirstBootPrompt)" ]; do
	sleep 1; i=$((i + 1))
done
prompt=$(team_of FirstBootPrompt)
server=$(team_of servers/app_server)
if [ -z "$prompt" ] || [ -z "$server" ]; then
	echo "FAIL: no first boot prompt ('$prompt') or no app_server" \
		"('$server'): is this a first boot?"
	exit 1
fi
if [ -n "$(team_of /system/Tracker)" ]; then
	echo "FAIL: Tracker runs already"
	exit 1
fi
sleep 10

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
if [ "$mode" = both ]; then
	kill -9 $prompt 2> /dev/null
fi

# the desktop is announced once the app_server has set it up
sleep 20

result=0
after=$(team_of FirstBootPrompt)
running=$(count_of FirstBootPrompt)
launched=$(launches x-vnd.haiku-firstbootprompt)
if [ "$running" -eq 1 ]; then
	echo "ok: the first boot prompt runs (team $after, $prompt before;" \
		"launched $launched times)"
else
	echo "FAIL: $running first boot prompts run after the app_server was" \
		"restarted (launched $launched times)"
	result=1
fi
if [ "$mode" = both ] && [ "$after" = "$prompt" ]; then
	echo "FAIL: the first boot prompt was not killed"
	result=1
fi
if [ -n "$(team_of /system/Tracker)" ]; then
	echo "FAIL: Tracker runs before the first boot prompt is done"
	result=1
fi

# Enter is the default button of the prompt: it starts the desktop
i=0; n=0
while [ $i -lt 120 ]; do
	if [ $((i % 15)) -eq 0 ]; then
		n=$((n + 1))
		echo "LAUNCH: sendkey ret $n" > /dev/dprintf
	fi
	[ -n "$(team_of /system/Tracker)" ] && [ -n "$(team_of /system/Deskbar)" ] \
		&& break
	sleep 1; i=$((i + 1))
done
if [ -n "$(team_of /system/Tracker)" ] && [ -n "$(team_of /system/Deskbar)" ]; then
	echo "ok: the desktop came ${i}s after Enter was asked for"
else
	echo "FAIL: no desktop 120 s after Enter was asked for"
	result=1
fi

sleep 5
if [ -n "$(team_of FirstBootPrompt)" ]; then
	echo "FAIL: the first boot prompt still runs with the desktop"
	result=1
fi

[ $result -eq 0 ] && echo PASS
exit $result

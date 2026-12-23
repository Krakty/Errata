#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A service of the system launch_daemon that ends twice in a row is
# launched again with a delay, and the launch_daemon writes that to the
# syslog. syslog() looks the syslog_daemon up at the launch_daemon:
# libroot keeps the launch_daemon from asking itself, but only did so if
# its main thread was the first to ask for its port. Once another thread
# of the launch_daemon had done that (as the one that asks the registrar
# whether the system is shutting down before a service is launched
# again), the looper waited for its own answer for good, and with it
# every team that looks up a server.
#
# Kills the power_daemon twice, and checks that it runs again and that
# the launch_daemon and the roster still answer.
#
# Run it in a test system, at least 30 seconds after the power_daemon
# was last restarted.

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

daemon=$(team_of servers/power_daemon)
if [ -z "$daemon" ]; then
	echo "FAIL: the power_daemon must be running"
	exit 1
fi

result=0
for i in 1 2 3; do
	kill -9 $daemon
	new=$(wait_new servers/power_daemon $daemon 60)
	if [ -z "$new" ]; then
		echo "FAIL: the power_daemon was not restarted after kill $i"
		result=1
		break
	fi
	daemon=$new
	sleep 1
done
[ $result -eq 0 ] && echo "ok: the power_daemon was restarted 3 times"

if timeout 20 roster > /dev/null 2>&1; then
	echo "ok: the roster answers"
else
	echo "FAIL: the roster doesn't answer"
	result=1
fi
if timeout 20 launch_roster list > /dev/null 2>&1; then
	echo "ok: the launch_daemon answers"
else
	echo "FAIL: the launch_daemon doesn't answer"
	result=1
fi

[ $result -eq 0 ] && echo PASS
exit $result

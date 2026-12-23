#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A BMessenger made from the signature of an application that the
# launch_daemon knows as a job, but has not launched, never came back:
# "hey application/x-vnd.Haiku-LaunchBox get Name" hung, with or without
# -t, while "hey LaunchBox get Name" answered at once.
#
# BMessenger asks the launch_daemon for the port of the signature first.
# The daemon kept the request of a job that is not a service until the job
# would be launched. LaunchBox is such a job (data/launch/user), launched
# only when its "autostart" setting is on; started by hand, the daemon does
# not count it as launched.
#
# Runs on the guest, in a session where LaunchBox was not started by the
# launch_daemon: starts it by hand and talks to it by signature.
#
# usage: unlaunched_job_messenger_test.sh

signature=application/x-vnd.Haiku-LaunchBox

if launch_roster info x-vnd.Haiku-LaunchBox 2> /dev/null \
		| grep -q 'launched = bool(true)'; then
	echo "SKIP: LaunchBox was started by the launch_daemon"
	exit 2
fi

started=no
if ! pidof LaunchBox > /dev/null; then
	/system/apps/LaunchBox > /dev/null 2>&1 &
	started=yes
	sleep 4
fi

start=$(date +%s)
reply=$(timeout 20 hey -t 5 $signature get Name 2>&1)
status=$?
echo "hey by signature: exit status $status after $(($(date +%s) - start)) s"
echo "$reply" | grep result

[ $started = yes ] && kill $(pidof LaunchBox) 2> /dev/null

case "$reply" in
	*'"LaunchBox"'*)
		echo PASS
		exit 0
		;;
esac
echo "FAIL: no answer from LaunchBox by its signature"
exit 1

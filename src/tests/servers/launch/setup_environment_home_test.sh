#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The launch_daemon sets HOME to the home directory of the session's user
# (from the user database) before it evaluates /system/boot/SetupEnvironment
# for its jobs. The script replaced it with a hard coded /boot/home (Haiku
# ticket #18388).
#
# The test evaluates the script as BaseJob::_GetSourceFileEnvironment()
# does ('. script; export -p' in /bin/sh), with a HOME set and without, and
# checks the HOME it exports.
#
# usage: setup_environment_home_test.sh [path/to/SetupEnvironment]

script=${1:-/boot/system/boot/SetupEnvironment}
failures=0

exportedHome()
{
	"$@" /bin/sh -c ". \"$script\"; export -p" 2>/dev/null \
		| grep -E '^(declare -x|export) HOME=' | sed 's/.*HOME="\(.*\)"/\1/'
}

home=$(exportedHome env HOME=/boot/home/other_user)
if [ "$home" = "/boot/home/other_user" ]; then
	echo "ok: the HOME set by the launch_daemon is kept"
else
	echo "FAIL: HOME=/boot/home/other_user became '$home'"
	failures=$((failures + 1))
fi

home=$(exportedHome env -u HOME)
if [ "$home" = "/boot/home" ]; then
	echo "ok: without a HOME, it is /boot/home"
else
	echo "FAIL: without a HOME, it is '$home'"
	failures=$((failures + 1))
fi

echo "$failures failure(s)"
[ $failures -eq 0 ]

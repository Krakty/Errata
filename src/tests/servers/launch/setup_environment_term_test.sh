#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Applications started by the launch_daemon (Tracker, Deskbar, and what
# they start) get the environment that /system/boot/SetupEnvironment
# exports (the "env" of their job in data/launch/user). TERM was not among
# it, so getenv("TERM") returned NULL in applications started from Tracker
# (Haiku ticket #8602); BeOS set it to "dumb".
#
# The test evaluates the script as BaseJob::_GetSourceFileEnvironment()
# does ('. script; export -p' in /bin/sh, without a TERM in the
# environment), and checks that it exports TERM=dumb, and that it keeps a
# TERM that is already set.
#
# usage: setup_environment_term_test.sh [path/to/SetupEnvironment]

script=${1:-/boot/system/boot/SetupEnvironment}
failures=0

exported=$(env -u TERM /bin/sh -c ". \"$script\"; export -p" 2>/dev/null \
	| grep -E '^(declare -x|export) TERM=')
if echo "$exported" | grep -q 'TERM="dumb"'; then
	echo "ok: TERM is exported as \"dumb\" without a terminal"
else
	echo "FAIL: TERM is not exported without a terminal (got: '$exported')"
	failures=$((failures + 1))
fi

kept=$(env TERM=xterm-256color /bin/sh -c ". \"$script\"; echo \$TERM" \
	2>/dev/null)
if [ "$kept" = "xterm-256color" ]; then
	echo "ok: an existing TERM is kept"
else
	echo "FAIL: an existing TERM is replaced (got: '$kept')"
	failures=$((failures + 1))
fi

echo "$failures failure(s)"
[ $failures -eq 0 ]

#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A job that requires a job whose condition is not met (Haiku ticket
# #19956): the launch_daemon recursed between the two jobs in _LaunchJob()
# until its stack overflowed.
#
# Runs test_launch_daemon (built with TEST_MODE: it reads its jobs from
# /boot/home/test_launch only) as a user session daemon, and checks that it
# launches the dependent job and is still alive afterwards.
#
# usage: skipped_requirement_test.sh [path/to/test_launch_daemon]

daemon=${1:-$(dirname "$0")/test_launch_daemon}
launchDir=/boot/home/test_launch
work=$(mktemp -d /boot/home/skipped_requirement_test.XXXXXX)

if [ -e "$launchDir" ]; then
	echo "$launchDir exists already, not touching it" >&2
	exit 2
fi
mkdir -p "$launchDir"

# As in the user session: first-login (not met after the first boot)
# requires the Deskbar, which waits for an event. The dependent job is put
# on the pending list of first-login, and launched from there once the
# Deskbar is launched.
cat > "$launchDir/jobs" <<EOF
job late-service {
	launch /bin/sh -c "touch $work/late-ran; exec sleep 60"
	on file_created $work/go
}

job skipped-requirement {
	launch /bin/sh -c "touch $work/requirement-ran"
	if file_exists $work/does-not-exist
	requires late-service
}

job needs-skipped-requirement {
	launch /bin/sh -c "touch $work/dependant-ran"
	requires skipped-requirement
}
EOF

"$daemon" "$(id -un)" &
pid=$!
sleep 1
touch "$work/go"

for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "$work/dependant-ran" ] && break
	sleep 0.5
done
sleep 1

failures=0
if [ -e "$work/late-ran" ]; then
	echo "ok: the event triggered job was launched"
else
	echo "FAIL: the event triggered job was not launched"
	failures=$((failures + 1))
fi
if [ -e "$work/dependant-ran" ]; then
	echo "ok: the dependent job was launched"
else
	echo "FAIL: the dependent job was not launched"
	failures=$((failures + 1))
fi
if [ -e "$work/requirement-ran" ]; then
	echo "FAIL: the job whose condition is not met was launched"
	failures=$((failures + 1))
else
	echo "ok: the job whose condition is not met was skipped"
fi
# A crashed daemon is stopped by the debug_server (an alert, or the
# Debugger): it is still there, but the dependent job never ran.
if kill -0 $pid 2>/dev/null; then
	echo "ok: launch_daemon $pid is still there"
else
	echo "FAIL: launch_daemon $pid is gone"
	failures=$((failures + 1))
fi
if ps | grep -v grep | grep -q "Debugger.*--team $pid"; then
	echo "FAIL: launch_daemon $pid is in the debugger"
	failures=$((failures + 1))
fi

kill -9 $pid 2>/dev/null
for team in $(ps | grep -e "Debugger.*--team $pid" -e "sleep 60" \
		| grep -v grep | awk '{print $(NF-3)}'); do
	kill -9 $team 2>/dev/null
done
rm -rf "$launchDir" "$work"

echo "$failures failure(s)"
[ $failures -eq 0 ]

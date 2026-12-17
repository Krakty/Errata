#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A job that is amended by a second launch file, which repeats one of its
# requirements, must still launch. The launch_daemon added the requirement
# twice, and Job::Init() took the second one for a cyclic dependency: the
# job failed with "General system error" and was dropped. The system
# launch_daemon adds the "init" requirement to every job it reads, so any
# file amending a system service (as in
# /boot/system/non-packaged/data/launch) disabled that service.
#
# Runs test_launch_daemon (built with TEST_MODE: it reads its jobs from
# /boot/home/test_launch only) as a user session daemon.
#
# usage: amend_requirement_test.sh [path/to/test_launch_daemon]

daemon=${1:-$(dirname "$0")/test_launch_daemon}
launchDir=/boot/home/test_launch
work=$(mktemp -d /boot/home/amend_requirement_test.XXXXXX)

if [ -e "$launchDir" ]; then
	echo "$launchDir exists already, not touching it" >&2
	exit 2
fi
mkdir -p "$launchDir"

cat > "$launchDir/a-jobs" <<EOF
job base-job {
	launch /bin/sh -c "touch $work/base-ran"
}

job amended-job {
	launch /bin/sh -c "touch $work/original-ran"
	requires base-job
}
EOF

cat > "$launchDir/b-override" <<EOF
job amended-job {
	launch /bin/sh -c "touch $work/amended-ran"
	requires base-job
}
EOF

"$daemon" "$(id -un)" &
pid=$!

for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "$work/amended-ran" ] && break
	sleep 0.5
done
sleep 1

failures=0
if [ -e "$work/base-ran" ]; then
	echo "ok: the required job was launched"
else
	echo "FAIL: the required job was not launched"
	failures=$((failures + 1))
fi
if [ -e "$work/amended-ran" ]; then
	echo "ok: the amended job was launched with its new arguments"
else
	echo "FAIL: the amended job was not launched"
	failures=$((failures + 1))
fi
if [ -e "$work/original-ran" ]; then
	echo "FAIL: the amended job was launched with its old arguments"
	failures=$((failures + 1))
fi

kill -9 $pid 2>/dev/null
for team in $(ps | grep -e "Debugger.*--team $pid" | grep -v grep \
		| awk '{print $(NF-3)}'); do
	kill -9 $team 2>/dev/null
done
rm -rf "$launchDir" "$work"

echo "$failures failure(s)"
[ $failures -eq 0 ]

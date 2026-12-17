#!/bin/sh
# SPDX-License-Identifier: MIT
#
# An "env" script shared by several jobs and targets (as
# /system/boot/SetupEnvironment is in data/launch/user) must be evaluated
# only once: it sources the user's UserSetupEnvironment, which ran once for
# each job using it (Haiku ticket #20489: logger lines in it appeared two
# or three times in the syslog).
#
# Runs test_launch_daemon (built with TEST_MODE: it reads its jobs from
# /boot/home/test_launch only) as a user session daemon, with three jobs
# using the same script, which counts its evaluations.
#
# usage: source_environment_once_test.sh [path/to/test_launch_daemon]

daemon=${1:-$(dirname "$0")/test_launch_daemon}
launchDir=/boot/home/test_launch
work=$(mktemp -d /boot/home/source_environment_once_test.XXXXXX)

if [ -e "$launchDir" ]; then
	echo "$launchDir exists already, not touching it" >&2
	exit 2
fi
mkdir -p "$launchDir"

cat > "$work/environment" <<EOF
echo evaluated >> "$work/count"
export SOURCE_ENVIRONMENT_TEST=yes
EOF

cat > "$launchDir/jobs" <<EOF
job first-job {
	env $work/environment
	launch /bin/sh -c "echo \\\$SOURCE_ENVIRONMENT_TEST > $work/first-ran"
}

job second-job {
	env $work/environment
	launch /bin/sh -c "echo \\\$SOURCE_ENVIRONMENT_TEST > $work/second-ran"
}

job third-job {
	env $work/environment
	launch /bin/sh -c "echo \\\$SOURCE_ENVIRONMENT_TEST > $work/third-ran"
}
EOF

"$daemon" "$(id -un)" &
pid=$!

for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "$work/first-ran" ] && [ -e "$work/second-ran" ] \
		&& [ -e "$work/third-ran" ] && break
	sleep 0.5
done
sleep 1

failures=0
for job in first second third; do
	value=$(cat "$work/$job-ran" 2>/dev/null)
	if [ "$value" = "yes" ]; then
		echo "ok: $job job got the script's environment"
	else
		echo "FAIL: $job job did not get the script's environment" \
			"(got '$value')"
		failures=$((failures + 1))
	fi
done

count=$(cat "$work/count" 2>/dev/null | wc -l)
if [ "$count" -eq 1 ]; then
	echo "ok: the script was evaluated once"
else
	echo "FAIL: the script was evaluated $count times"
	failures=$((failures + 1))
fi

kill -9 $pid 2>/dev/null
rm -rf "$launchDir" "$work"

echo "$failures failure(s)"
[ $failures -eq 0 ]

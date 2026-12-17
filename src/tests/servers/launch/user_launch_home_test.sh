#!/bin/sh
# SPDX-License-Identifier: MIT
#
# A package puts the jobs it wants started in each user session into
# $dataDir/user_launch. The user session launch_daemon only read that
# directory in the system hierarchy, so the same package installed in the
# home hierarchy never had its job started (Haiku ticket #13040).
#
# The test puts a job into ~/config/non-packaged/data/user_launch and runs
# the given launch_daemon as a second user session daemon ("launch_daemon
# <user>", as root), then checks that the job ran. Run it on a test
# machine: the extra session daemon also tries to start the services of
# the default user session, which are running already.
#
# usage: user_launch_home_test.sh [path/to/launch_daemon]

daemon=${1:-/system/servers/launch_daemon}
dir=$(finddir B_USER_NONPACKAGED_DATA_DIRECTORY)/user_launch
file=$dir/user_launch_home_test
marker=$(mktemp -u /boot/home/user_launch_home_test.XXXXXX)
# control: a job in ~/config/non-packaged/data/launch, always read
controlDir=$(finddir B_USER_NONPACKAGED_DATA_DIRECTORY)/launch
controlFile=$controlDir/user_launch_home_test_control
controlMarker=$marker.control

if [ -e "$file" ]; then
	echo "$file exists already, not touching it" >&2
	exit 2
fi
mkdir -p "$dir" "$controlDir"
cat > "$file" <<EOF
job x-vnd.test-user-launch-home {
	launch /bin/touch $marker
}
EOF
cat > "$controlFile" <<EOF
job x-vnd.test-user-launch-home-control {
	launch /bin/touch $controlMarker
}
EOF

"$daemon" "$(id -un)" > /dev/null 2>&1 &
pid=$!

for i in 1 2 3 4 5 6 7 8 9 10; do
	[ -e "$marker" ] && [ -e "$controlMarker" ] && break
	sleep 0.5
done

kill -9 $pid 2>/dev/null
rm -f "$file" "$controlFile"
rmdir "$dir" 2>/dev/null

failures=0
if [ -e "$controlMarker" ]; then
	echo "ok: the control job from ~/config/non-packaged/data/launch was launched"
	rm -f "$controlMarker"
else
	echo "FAIL: the control job was not launched either: test setup broken"
	failures=$((failures + 1))
fi
if [ -e "$marker" ]; then
	echo "ok: the job from the home hierarchy's user_launch was launched"
	rm -f "$marker"
else
	echo "FAIL: the job from the home hierarchy's user_launch was not launched"
	failures=$((failures + 1))
fi

echo "$failures failure(s)"
[ $failures -eq 0 ]

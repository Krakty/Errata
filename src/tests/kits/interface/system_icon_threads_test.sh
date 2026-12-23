#!/bin/sh
# SPDX-License-Identifier: MIT
# Runs SystemIconThreadsTest many times: threads that ask for their first
# system icon at the same time raced in BIconUtils::GetSystemIcon(), and
# the program crashed now and then. With the debug_server set to save a
# report and kill, a crash shows as a failed run.
#
# Usage: system_icon_threads_test.sh [<SystemIconThreadsTest path> [runs]]

test="${1:-./SystemIconThreadsTest}"
runs="${2:-300}"

failed=0
i=0
while [ $i -lt $runs ]; do
	"$test" > /dev/null 2>&1 || failed=$((failed + 1))
	i=$((i + 1))
done

echo "$failed of $runs runs failed"
if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

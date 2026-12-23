#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #19413: a URL opened in a browser that fails to start showed no
# error.
#
# Runs on the guest. Makes an application that cannot start (a copy of
# DeskCalc that asks for a library which does not exist), makes it the
# preferred application for http URLs, and opens a URL
#  - as an application does, with BUrl::OpenWithPreferredApplication()
#    (UrlOpenFailureTest): an alert must name the application;
#  - with "open", run by a program that does not read its error output: the
#    alert must be there, too;
#  - with "open" in a terminal: the error is printed, no alert.
# The preferred application is restored afterwards.
#
# Usage: url_open_failure_test.sh <UrlOpenFailureTest path> [<open path>]

test="${1:-./UrlOpenFailureTest}"
open="${2:-/bin/open}"
dir=/boot/home/url_open_failure_test
type=application/x-vnd.Be.URL.http
signature=application/x-vnd.Errata-BrokenBrowser
url=http://example.org/url_open_failure_test

previous=$(setmime -dump $type | sed -n 's/.*-preferredAppSig \([^ ]*\).*/\1/p')

rm -rf $dir
mkdir -p $dir
cp /boot/system/apps/DeskCalc $dir/BrokenBrowser
sed -i 's/libbe\.so/libbX.so/g' $dir/BrokenBrowser
addattr -t mime BEOS:APP_SIG $signature $dir/BrokenBrowser
setmime -set $signature -preferredApp $dir/BrokenBrowser
setmime -set $type -preferredAppSig $signature

failed=0

echo "-- application"
$test $url BrokenBrowser || failed=1

echo "-- open, error output not on a terminal"
$open $url > $dir/open.out 2>&1 < /dev/null &
sleep 3
if ps -a | grep -q '[w]>URL launch failed'; then
	echo "alert shown"
else
	echo "FAIL: no alert"
	failed=1
fi
kill $! 2> /dev/null
wait $! 2> /dev/null

echo "-- open, error output on a terminal"
# "script"-less: give it the terminal of a Terminal window
rm -f $dir/open.done
Terminal -t url_open_failure_test /bin/sh -c \
	"$open $url; echo \$? > $dir/open.done; sleep 2" > /dev/null 2>&1 &
terminal=$!
sleep 5
if ps -a | grep -q '[w]>URL launch failed'; then
	echo "FAIL: alert although the error went to a terminal"
	failed=1
elif [ "$(cat $dir/open.done 2> /dev/null)" = 1 ]; then
	echo "no alert, open failed with 1"
else
	echo "FAIL: open did not fail: $(cat $dir/open.done 2>&1)"
	failed=1
fi
kill $terminal 2> /dev/null

if [ -n "$previous" ]; then
	setmime -set $type -preferredAppSig $previous
fi
setmime -remove $signature
rm -rf $dir

if [ $failed = 0 ]; then
	echo PASS
	exit 0
fi
echo FAIL
exit 1

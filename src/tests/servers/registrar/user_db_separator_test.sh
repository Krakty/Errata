#!/bin/sh
#
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Ticket #16611: the registrar wrote users and groups to /etc/passwd,
# /etc/shadow and /etc/group without checking their fields. A ':' in a name,
# real name, home or shell (or a ',' in a name, which separates group
# members) produced entries that are split into wrong fields the next time
# the files are read: "useradd 'user:::'" wrote "user::::x:1001:...", which
# reads back as the user "user".
#
# The test asks the registrar (through useradd/groupadd) for such users and
# groups. Each request must fail and leave the files unchanged. A valid user
# and group are still added (and removed again). Run it as root; it removes
# whatever it added.

failures=0
passwd_before=$(cat /etc/passwd)
group_before=$(cat /etc/group)
shadow_before=$(cat /etc/shadow)

cleanup()
{
	userdel "sep:test" 2> /dev/null
	userdel "sep,test" 2> /dev/null
	userdel septest1 2> /dev/null
	userdel septest2 2> /dev/null
	userdel septest3 2> /dev/null
	userdel septest4 2> /dev/null
	groupdel "sepgrp:x" 2> /dev/null
	groupdel "sepgrp,x" 2> /dev/null
	groupdel sepgrp1 2> /dev/null
}
trap cleanup EXIT

expect_refused()
{
	description=$1
	shift
	if "$@" > /dev/null 2>&1; then
		echo "FAIL: $description: accepted"
		failures=$((failures + 1))
	else
		echo "ok: $description: refused"
	fi
}

expect_refused "user name with ':'" useradd "sep:test"
expect_refused "user name with ','" useradd "sep,test"
expect_refused "real name with ':'" useradd -n "Real: Name" septest1
expect_refused "home with ':'" useradd -d "/boot/home/a:b" septest2
expect_refused "shell with ':'" useradd -s "/bin/sh:x" septest3
expect_refused "group name with ':'" groupadd "sepgrp:x"
expect_refused "group name with ','" groupadd "sepgrp,x"

if [ "$(cat /etc/passwd)" != "$passwd_before" ]; then
	echo "FAIL: /etc/passwd changed:"
	cat /etc/passwd
	failures=$((failures + 1))
fi
if [ "$(cat /etc/shadow)" != "$shadow_before" ]; then
	echo "FAIL: /etc/shadow changed"
	failures=$((failures + 1))
fi
if [ "$(cat /etc/group)" != "$group_before" ]; then
	echo "FAIL: /etc/group changed:"
	cat /etc/group
	failures=$((failures + 1))
fi

# valid entries still work; a ',' is fine in a real name
if useradd -n "Test, User" septest4 && grep -q "^septest4:x:" /etc/passwd; then
	echo "ok: valid user added"
else
	echo "FAIL: valid user not added"
	failures=$((failures + 1))
fi
if groupadd sepgrp1 && grep -q "^sepgrp1:x:" /etc/group; then
	echo "ok: valid group added"
else
	echo "FAIL: valid group not added"
	failures=$((failures + 1))
fi

echo "$failures failures"
[ $failures -eq 0 ]

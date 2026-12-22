#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku tickets #7374 and #18491: the "Match header" incoming mail filter did
# nothing. It only went on if the new mail file had an attribute called
# "Subject" (it never has), it looked the header field up in the attribute
# message under its header name ("Subject") while that message holds
# "MAIL:subject", a wildcard value like "*spam*" (as the settings suggest)
# was escaped into a literal '*', and a "Move to" only renamed the file
# inside the inbox.
#
# The test fetches four mails from pop3_test_server.py through a POP3
# account with one filter on "Subject":
#  - "*spam*", action "Move to" <inbox>/Spam: mails 1 and 3 (one with an
#    RFC 2047 encoded subject) must end up in Spam, mails 2 and 4 (spam only
#    in the body) in the inbox;
#  - plain text "spam" (matches anywhere in the field), action "Set flags
#    to" "S": only mails 1 and 3 get MAIL:filter_flags;
#  - "*spam*", action "Move to" a folder on a second volume (a BFS image
#    mounted on /match_header_test): BEntry::MoveTo() cannot move across
#    volumes, so the mail has to be copied there with its attributes.
#    Mails 1 and 3 must end up there, complete and with their MAIL:
#    attributes, and nothing of them may stay in the inbox.
#
# Needs pop3_test_server.py (in this directory) running, reachable at
# <server> <port> (from a QEMU guest, the host is 10.0.2.2), and
# pop3_filter_tool built for the guest in the current directory.
#
# To test builds that are not installed, put libmail.so into <libdir> and
# the MatchHeader add-on anywhere:
#   MATCH_HEADER_ADDON=<path> match_header_filter_test.sh <server> <port> <libdir>
# The mail_daemon is then started with <libdir> in LIBRARY_PATH.
#
# Usage: match_header_filter_test.sh <server> <port> [libdir]
server=${1:-10.0.2.2}
port=${2:-1110}
libdir=$3
name=pop3filtertest
dest=/boot/home/mail/$name
tool=./pop3_filter_tool
wait_check=10
failures=0

check() {
	local what=$1 got=$2 want=$3
	if [ "$got" = "$want" ]; then
		echo "ok   $what: \"$got\""
	else
		echo "FAIL $what: \"$got\", expected \"$want\""
		failures=$((failures + 1))
	fi
}

# numbers of the test mails in a folder, from their "Message N." body line
mails_in() {
	local numbers="" f
	for f in "$1"/*; do
		[ -f "$f" ] || continue
		n=$(grep -ao "Message [0-9]\." "$f" | head -1 | tr -dc 0-9)
		[ -z "$n" ] && grep -q "is in the body" "$f" && n=4
		numbers="$numbers $n"
	done
	echo $(echo $numbers | tr ' ' '\n' | sort -n)
}

flagged_in() {
	local numbers="" f
	for f in "$1"/*; do
		[ -f "$f" ] || continue
		[ -n "$(catattr -d MAIL:filter_flags "$f" 2>/dev/null)" ] || continue
		n=$(grep -ao "Message [0-9]\." "$f" | head -1 | tr -dc 0-9)
		[ -z "$n" ] && grep -q "is in the body" "$f" && n=4
		numbers="$numbers $n"
	done
	echo $(echo $numbers | tr ' ' '\n' | sort -n)
}

run_account() {
	$tool quit > /dev/null 2>&1
	sleep 2
	$tool remove $name > /dev/null
	rm -rf "$dest"
	mkdir -p "$dest/Spam"
	$tool account $name "$server" "$port" "$dest" Subject "$@" \
		> /dev/null || exit 2
	if [ -n "$libdir" ]; then
		(LIBRARY_PATH="$libdir:${LIBRARY_PATH:-/boot/system/lib}" \
			/system/servers/mail_daemon \
			> /dev/null 2>&1 < /dev/null &)
		sleep 2
	fi
	$tool check > /dev/null
	sleep $wait_check
}

run_account "*spam*" move "$dest/Spam"
check "move: mails in the inbox" "$(mails_in "$dest")" "2 4"
check "move: mails in Spam" "$(mails_in "$dest/Spam")" "1 3"

run_account spam flags S
check "flags: mails in the inbox" "$(mails_in "$dest")" "1 2 3 4"
check "flags: mails with MAIL:filter_flags" "$(flagged_in "$dest")" "1 3"

# a folder on a second volume
image=/boot/home/match_header_test_$$.img
mountpoint=/match_header_test
release() {
	# Tracker looks at a new volume for a moment; retry until it lets go.
	for _ in $(seq 10); do
		df $mountpoint 2> /dev/null | grep -q match_header_test || return 0
		unmount $mountpoint 2> /dev/null && return 0
		sleep 1
	done
}
dd if=/dev/zero of="$image" bs=1M count=16 2> /dev/null
mkfs -q -t bfs "$image" match_header_test > /dev/null \
	|| { echo "setup failed: mkfs"; exit 2; }
mkdir -p $mountpoint
mount "$image" $mountpoint || { echo "setup failed: mount"; exit 2; }
mkdir -p $mountpoint/Spam

run_account "*spam*" move "$mountpoint/Spam"
check "move to another volume: mails in the inbox" "$(mails_in "$dest")" \
	"2 4"
check "move to another volume: mails there" \
	"$(mails_in "$mountpoint/Spam")" "1 3"
complete=""
for f in "$mountpoint"/Spam/*; do
	[ -f "$f" ] || continue
	n=$(grep -ao "Message [0-9]\." "$f" | head -1 | tr -dc 0-9)
	subject=$(catattr -d MAIL:subject "$f" 2> /dev/null)
	type=$(catattr -d BEOS:TYPE "$f" 2> /dev/null)
	echo "     $mountpoint/Spam: mail $n, MAIL:subject \"$subject\"," \
		"BEOS:TYPE $type, $(stat -c %s "$f") bytes"
	if [ -n "$subject" ] && [ "$type" = "text/x-email" ] \
			&& grep -q "^Message-ID: <pop3-test-$n@" "$f"; then
		complete="$complete $n"
	fi
done
check "move to another volume: complete, with attributes" \
	"$(echo $(echo $complete | tr ' ' '\n' | sort -n))" "1 3"

$tool quit > /dev/null 2>&1
$tool remove $name > /dev/null
rm -rf "$dest"
sleep 2
release
rmdir $mountpoint 2> /dev/null
rm -f "$image"
echo "$failures failure(s)"
[ $failures -eq 0 ]

#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #11893: an application with the B_ARGV_ONLY flag that was
# launched for a document (Tracker, "open") did not get the document: it is
# not sent messages, and BRoster::Launch() put the document into argv only
# when the caller passed other arguments as well.
#
# This test runs on Haiku. It makes a shell script with B_ARGV_ONLY and
# B_MULTIPLE_LAUNCH that logs its arguments, makes it the preferred
# application of two files, and opens them with the given "open" (default:
# the installed one). "open" hands the files to the running Tracker, which
# launches the application with BRoster::Launch(): to test a libbe.so, run
# a copy of Tracker with that libbe.so in its lib folder. Needs rc and
# resattr.
#
# Usage: argv_only_launch_test.sh [open command]
open=${1:-open}
dir=$(mktemp -d /boot/home/argv_only_launch_test.XXXXXX) || exit 2
trap 'rm -rf "$dir"' EXIT
cd "$dir" || exit 2

cat > handler << EOF
#!/bin/sh
echo "\$#:\$*" >> "$dir/log"
EOF
chmod +x handler
cat > handler.rdef << EOF
resource app_signature "application/x-vnd.RenkuOS-argv-only-test";
resource app_flags B_MULTIPLE_LAUNCH | B_ARGV_ONLY;
EOF
rc -o handler.rsrc handler.rdef && resattr -o handler handler.rsrc || exit 2
mimeset -f handler

for name in one two; do
	echo "$name" > "$name.doc"
	addattr -t mime BEOS:TYPE text/x-vnd.RenkuOS-argv-only-test "$name.doc"
	addattr -t mime BEOS:PREF_APP application/x-vnd.RenkuOS-argv-only-test \
		"$name.doc"
done

"$open" one.doc two.doc
for _ in 1 2 3 4 5 6 7 8 9 10; do
	[ -f log ] && [ "$(wc -l < log)" -ge 2 ] && break
	sleep 1
done

echo "handler was started with (argument count:arguments):"
sort log
expected=$(printf '1:%s/one.doc\n1:%s/two.doc' "$dir" "$dir")
if [ "$(sort log)" = "$expected" ]; then
	echo "PASS: each launch got its document in argv"
	exit 0
fi
echo "FAIL: the documents were not passed in argv"
exit 1

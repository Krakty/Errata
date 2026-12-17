#!/bin/bash
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #14912: Tracker's SelectRefs() ('Tsel' message) turned the
# file name into a regular expression without escaping it, so asking for
# "a+b.txt" selected "aab.txt" instead.
#
# Runs in the guest, with a running Tracker (the one under test). Exits 0
# when every file asked for is the one selected.
dir=$HOME/select_refs_test
rm -rf "$dir"
mkdir "$dir"
names=("a+b.txt" "aab.txt" "x.y" "xzy" "(c)" "[d]" "e^f$")
for name in "${names[@]}"; do
	touch "$dir/$name"
done
open "$dir"
sleep 2

failures=0
for name in "${names[@]}"; do
	hey Tracker Tsel with refs="file($dir/$name)" > /dev/null 2>&1
	sleep 1.5
	selected=$(hey Tracker get Selection of Poses of Window select_refs_test \
		2>&1 | sed -n 's/.*: //p' | tr '\n' ' ' | sed 's/ $//')
	if [ "$selected" = "$dir/$name" ]; then
		echo "ok:   asked for \"$name\", selected \"$selected\""
	else
		echo "FAIL: asked for \"$name\", selected \"$selected\""
		failures=$((failures + 1))
	fi
done

hey Tracker quit Window select_refs_test > /dev/null 2>&1
rm -rf "$dir"
echo "$failures failure(s)"
[ $failures -eq 0 ]

#!/bin/bash
# SPDX-License-Identifier: MIT
#
# HaikuDepot: after "Install" leads to the "Package problems" window and the
# user cancels it, the package must again offer its "Install" button.
# InstallPackageProcess read the state to restore after it had already set
# the package to PENDING, so cancelling "restored" PENDING and the package
# view showed no action button at all until HaikuDepot was restarted.
#
# The test builds a local package that requires a package nobody provides,
# opens it in HaikuDepot, sends the window the message of its "Install"
# button, closes the problem window (which cancels, see
# ProblemWindow::QuitRequested()) and looks for the button again. The solver
# refreshes the repositories first, so the problem window can take a few
# minutes. It drives the GUI with hey, so it needs a running desktop.
# Usage: install_button_after_problem_cancel_test.sh [path to HaikuDepot]
set -u
app=${1:-/boot/system/apps/HaikuDepot}
work=$(mktemp -d "$PWD/hd-problem-cancel.XXXXXX")
trap 'hey HaikuDepot quit > /dev/null 2>&1; rm -rf "$work"' EXIT
pkg=hdproblemcanceltest

mkdir -p "$work/root/data/$pkg"
echo test > "$work/root/data/$pkg/file"
cat > "$work/info" <<EOF
name $pkg
version 1.0-1
architecture any
summary "HaikuDepot problem window cancel test"
description "Requires a package that does not exist"
packager "test"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $pkg = 1.0 }
requires { nonexistent_dependency_for_$pkg >= 9 }
EOF
(cd "$work/root" && package create -q -i "$work/info" "$work/$pkg.hpkg") \
	|| exit 2

# Prints the hey specifier of the first view (depth first) in window $1
# whose Label is $2, e.g. 'View 1 of View 0 of View 2 of Window 0'.
find_label()
{
	local window=$1 label=$2 path=${3:-}
	local spec count i
	count=$(hey HaikuDepot count View of ${path}Window $window 2>/dev/null \
		| sed -n 's/.*"result" (B_INT32_TYPE) : \([0-9]*\).*/\1/p')
	for ((i = 0; i < ${count:-0}; i++)); do
		spec="View $i of ${path}"
		if hey HaikuDepot get Label of ${spec}Window $window 2>/dev/null \
				| grep -q "\"result\" (B_STRING_TYPE) : \"$label\""; then
			echo "${spec}Window $window"
			return 0
		fi
		find_label "$window" "$label" "$spec" && return 0
	done
	return 1
}

# Prints the index of the window titled $1.
find_window()
{
	local count i
	count=$(hey HaikuDepot count Window 2>/dev/null \
		| sed -n 's/.*"result" (B_INT32_TYPE) : \([0-9]*\).*/\1/p')
	for ((i = 0; i < ${count:-0}; i++)); do
		if hey HaikuDepot get Title of Window $i 2>/dev/null \
				| grep -q "\"result\" (B_STRING_TYPE) : \"$1"; then
			echo $i
			return 0
		fi
	done
	return 1
}

wait_for() # seconds command...
{
	local n=$1
	shift
	for ((t = 0; t < n; t++)); do
		"$@" && return 0
		sleep 1
	done
	return 1
}

# hey talks to one HaikuDepot: make it ours
for team in $(ps | awk '$1 ~ /\/HaikuDepot$/ { print $(NF - 3) }'); do
	kill "$team"
done
sleep 2
"$app" "$work/$pkg.hpkg" > "$work/HaikuDepot.log" 2>&1 &

window=$(wait_for 30 find_window "HaikuDepot - $pkg") \
	|| { echo "FAIL: package window did not open"; exit 2; }
button=$(wait_for 10 find_label $window "Install $pkg") \
	|| { echo "FAIL: no \"Install $pkg\" button at start"; exit 2; }
echo "start: \"Install $pkg\" is $button"
# let HaikuDepot finish setting up its model
sleep 10

failures=0
for round in 1 2; do
	# what the button sends (PackageAction::Message())
	hey HaikuDepot pkgi of Window $window with title='"Install"' \
		and package_name="\"$pkg\"" > /dev/null 2>&1
		# (no reply: hey's exit status is not useful here)
	wait_for 300 find_window "Package problems" > /dev/null \
		|| { echo "FAIL round $round: no \"Package problems\" window"; exit 2; }
	problems=$(find_window "Package problems")
	# closing the problem window cancels, like its Cancel button (#16681)
	hey HaikuDepot quit Window $problems > /dev/null 2>&1
	sleep 3
	# window indices change when windows come and go
	window=$(find_window "HaikuDepot - $pkg")
	if button=$(wait_for 10 find_label $window "Install $pkg"); then
		echo "round $round: ok, \"Install $pkg\" is back"
	else
		echo "FAIL round $round: no \"Install $pkg\" button after cancelling" \
			"the package problems"
		failures=$((failures + 1))
		break
	fi
done

if [ $failures -ne 0 ]; then
	exit 1
fi
echo PASS

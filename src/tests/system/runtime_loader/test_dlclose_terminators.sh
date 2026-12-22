#!/bin/sh
# SPDX-License-Identifier: MIT
# dlclose() of a library whose dependencies go away with it: the terminators
# of all of them must run while all of them are still mapped, including when
# a terminator calls a function for the first time (a lazily bound PLT entry
# is looked up in the scope of the dlopen()ed library, which goes away in the
# same call), and when a terminator dlclose()s another library and then goes
# on running. Builds the test in the given directory, on the target system.
set -eu

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: test_dlclose_terminators.sh build-directory}
mkdir -p "$build_dir"
cd "$build_dir"
build_dir=$(pwd)

lib_cflags="-O2 -Wall -Wextra -fPIC -shared"
gcc $lib_cflags -DDLCLOSE_LEAF "$source_dir/dlclose_terminator_libs.c" \
	-o libdlc_leaf.so
gcc $lib_cflags -DDLCLOSE_DEP "$source_dir/dlclose_terminator_libs.c" \
	-L. -ldlc_leaf -o libdlc_dep.so
gcc $lib_cflags -DDLCLOSE_ROOT "$source_dir/dlclose_terminator_libs.c" \
	-L. -ldlc_dep -o libdlc_root.so
g++ $lib_cflags "$source_dir/dlclose_terminator_cxx.cpp" -o libdlc_cxx.so
# Unoptimized, the global's destructor calls the library's own (weak) template
# instances through the PLT: they are found only in the dlopen()ed library
# itself, which is being unloaded.
g++ -O0 -fPIC -shared "$source_dir/dlclose_terminator_cxx.cpp" \
	-o libdlc_cxx_O0.so
# A terminator that dlclose()s another library and then goes on running
gcc $lib_cflags -DDLCLOSE_NESTED_INNER "$source_dir/dlclose_nested_libs.c" \
	-o libdlc_nested_inner.so
gcc $lib_cflags "$source_dir/dlclose_nested_libs.c" -o libdlc_nested_outer.so
gcc -O2 -Wall -Wextra "$source_dir/dlclose_terminator_test.c" \
	-o dlclose_terminator_test

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

# Haiku's default when LIBRARY_PATH is not set
default_path="%A/lib:/boot/system/non-packaged/lib:/boot/system/lib"
export LIBRARY_PATH="$build_dir:${LIBRARY_PATH:-$default_path}"

check() {
	name=$1
	expected=$2
	shift 2
	if output=$("$@" 2>&1); then
		case "$output" in
			*"$expected"*"dlclose done"*) ;;
			*) fail "$name: unexpected output: $output" ;;
		esac
	else
		fail "$name: exit status $?: $output"
	fi
}

for bind in lazy now; do
	if [ $bind = now ]; then
		export LD_BIND_NOW=1
	else
		unset LD_BIND_NOW || true
	fi
	check "$bind: dependency terminator binds a function" \
		"dep terminator ran" ./dlclose_terminator_test libdlc_root.so
	check "$bind: same, after a call into the root" \
		"dep terminator ran" \
		./dlclose_terminator_test libdlc_root.so dlclose_root_function
	check "$bind: C++ library from a C program" \
		"dlclose_cxx_length() = 100" \
		./dlclose_terminator_test libdlc_cxx.so dlclose_cxx_length
	check "$bind: C++ library, nothing called" "" \
		./dlclose_terminator_test libdlc_cxx.so
	check "$bind: unoptimized C++ library, nothing called" "" \
		./dlclose_terminator_test libdlc_cxx_O0.so
	check "$bind: terminator dlclose()s a library, then runs on" \
		"outer terminator finished" \
		./dlclose_terminator_test libdlc_nested_outer.so
	check "$bind: same, after a call through the inner library" \
		"outer terminator finished" \
		./dlclose_terminator_test libdlc_nested_outer.so dlclose_nested_outer
done

if [ $failures = 0 ]; then
	echo "test_dlclose_terminators: PASS"
else
	echo "test_dlclose_terminators: $failures failure(s)"
	exit 1
fi

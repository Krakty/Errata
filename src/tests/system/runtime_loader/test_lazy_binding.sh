#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds and runs lazy_binding_test.c with its libraries in the given
# directory (on the target system, with its compiler).
set -eu

# Only x86_64 binds PLT entries lazily. The other architectures resolve all
# of them when an image is loaded, which is what most of these checks would
# report as a failure.
case $(getarch 2> /dev/null || uname -m) in
	x86_64) ;;
	*)
		echo "test_lazy_binding: SKIPPED, no lazy binding on this architecture"
		exit 0
		;;
esac

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: test_lazy_binding.sh build-directory}
mkdir -p "$build_dir"
cd "$build_dir"
build_dir=$(pwd)

lib_cflags="-O2 -Wall -Wextra -fPIC -shared"
mkdir -p stub
gcc $lib_cflags "$source_dir/lazy_binding_lib.c" -o liblazy.so
gcc $lib_cflags -DLAZY_STUB "$source_dir/lazy_binding_lib.c" \
	-o stub/liblazy.so
gcc $lib_cflags "$source_dir/lazy_binding_version.c" \
	-Wl,--version-script="$source_dir/lazy_binding_version.map" \
	-o liblazy_version.so
gcc $lib_cflags "$source_dir/lazy_binding_late.c" -o liblazy_late.so
# The module's own lazy_late() reference stays undefined until called.
gcc $lib_cflags "$source_dir/lazy_binding_module.c" -L. -llazy \
	-o lazy_binding_module.so
gcc -O2 -Wall -Wextra "$source_dir/lazy_binding_test.c" -L. -llazy \
	-llazy_version -o lazy_binding_test
gcc -O2 -Wall -Wextra -Wl,-z,now "$source_dir/lazy_binding_test.c" -L. \
	-llazy -llazy_version -o lazy_binding_test_now

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }

# Haiku's default when LIBRARY_PATH is not set
default_path="%A/lib:/boot/system/non-packaged/lib:/boot/system/lib"
export LIBRARY_PATH="$build_dir:${LIBRARY_PATH:-$default_path}"

./lazy_binding_test all || fail "lazy binding"
LD_BIND_NOW=1 ./lazy_binding_test all || fail "LD_BIND_NOW=1"
./lazy_binding_test_now all || fail "-z now"

# liblazy.so without lazy_missing(): fine while it is not called ...
LIBRARY_PATH="$build_dir/stub:$LIBRARY_PATH" ./lazy_binding_test all \
	|| fail "unresolved symbol that is never called"
# ... a "symbol lookup error" when it is ...
if output=$(LIBRARY_PATH="$build_dir/stub:$LIBRARY_PATH" \
		./lazy_binding_test call-missing 2>&1); then
	fail "call of an unresolved symbol succeeded"
else
	case "$output" in
		*"symbol lookup error"*lazy_missing*) ;;
		*) fail "unexpected message: $output" ;;
	esac
fi
# ... and refused at start with LD_BIND_NOW or -z now.
LIBRARY_PATH="$build_dir/stub:$LIBRARY_PATH" LD_BIND_NOW=1 \
	./lazy_binding_test all > /dev/null 2>&1 \
	&& fail "LD_BIND_NOW=1 started with an unresolved symbol"
LIBRARY_PATH="$build_dir/stub:$LIBRARY_PATH" \
	./lazy_binding_test_now all > /dev/null 2>&1 \
	&& fail "-z now started with an unresolved symbol"

if [ $failures = 0 ]; then
	echo "test_lazy_binding: PASS"
else
	echo "test_lazy_binding: $failures failure(s)"
	exit 1
fi

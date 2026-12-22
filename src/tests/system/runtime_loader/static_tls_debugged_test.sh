#!/bin/bash
# SPDX-License-Identifier: MIT
#
# A program started under a debugger must load. strace and Debugger install
# their debug nub thread into the new team before its runtime loader runs, so
# the team has two threads when the runtime loader calls _kern_set_static_tls().
# The kernel used to refuse that call unless the team had a single thread,
# and every program then failed with "Could not set up the static TLS:
# Operation not allowed".
#
# Run on Haiku with a C compiler. Exits non-zero on failure.
set -u
work=$(mktemp -d "$PWD/tls-debugged.XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 2

failures=0
check()
{
	local name=$1
	shift
	local out
	out=$(strace -f -o "$work/$name.strace" "$@" 2>&1)
	local status=$?
	if [ $status -ne 0 ] || grep -q "static TLS" <<<"$out" \
			|| grep -q "loading_app_failed" "$work/$name.strace"; then
		echo "FAIL $name: status $status, output: $out"
		grep -E "set_static_tls|loading_app_failed" "$work/$name.strace"
		failures=$((failures + 1))
	else
		echo "ok   $name: $out"
	fi
}

# A program without TLS of its own still gets static TLS from libroot.
check true /bin/true

# A program with initial-exec TLS of its own, and a thread that reads it.
cat > tls.c <<'EOF'
#include <pthread.h>
#include <stdio.h>

__attribute__((tls_model("initial-exec"))) __thread int value = 42;

static void* run(void* arg) { return (void*)(long)value; }

int
main(void)
{
	pthread_t thread;
	void* result;
	if (pthread_create(&thread, NULL, run, NULL) != 0)
		return 1;
	pthread_join(thread, &result);
	printf("main %d thread %ld\n", value, (long)result);
	return value == 42 && (long)result == 42 ? 0 : 1;
}
EOF
gcc -O1 -o tls tls.c -lpthread || exit 2
check tls ./tls

if [ $failures -ne 0 ]; then
	echo "$failures failure(s)"
	exit 1
fi
echo "all passed"

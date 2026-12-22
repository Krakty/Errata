#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Threads on a stack of their own of PTHREAD_STACK_MIN bytes must start and
# see their static TLS when a library using the initial-exec TLS model is
# linked in or loaded with dlopen(). The stack has no room for the static
# TLS then; pthread_create() used to fail with B_BAD_VALUE.
#
# Run on Haiku with a C compiler. Exits non-zero on failure.
set -u
work=$(mktemp -d "$PWD/tls-small-stack.XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 2

cat > lib.c <<'EOF'
__attribute__((tls_model("initial-exec"))) __thread char block[2000] = {7};
__attribute__((tls_model("initial-exec"))) __thread int counter = 41;
int bump(void) { block[1999] = 1; return ++counter + block[0] - 7; }
EOF

cat > test.c <<'EOF'
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int (*sBump)(void);
static int sFailures;

static void*
run(void* arg)
{
	char local[1024];
	memset(local, 0x5a, sizeof(local));
	long result = sBump();
	result += sBump();
	return (void*)(result + local[100] - 0x5a);
}

static void
check(const char* what, size_t size, int ownStack)
{
	pthread_attr_t attr;
	pthread_t thread;
	void* stack = NULL;
	void* result = NULL;
	pthread_attr_init(&attr);
	if (ownStack) {
		stack = malloc(size);
		memset(stack, 0, size);
		pthread_attr_setstack(&attr, stack, size);
	} else
		pthread_attr_setstacksize(&attr, size);
	int error = pthread_create(&thread, &attr, run, NULL);
	if (error == 0)
		pthread_join(thread, &result);
	// each thread starts from 41: 42 + 43
	int ok = error == 0 && (long)result == 85;
	printf("%s: %s, %s of %zu bytes (error %d, result %ld)\n",
		ok ? "PASS" : "FAIL", what, ownStack ? "own stack" : "stack size",
		size, error, (long)result);
	sFailures += !ok;
	free(stack);
}

static void
check_all(const char* what)
{
	check(what, PTHREAD_STACK_MIN, 0);
	check(what, PTHREAD_STACK_MIN, 1);
	check(what, PTHREAD_STACK_MIN + 4096, 1);
	check(what, 256 * 1024, 1);
}

int
main(int argc, char** argv)
{
#ifdef LINKED
	extern int bump(void);
	sBump = bump;
	check_all("linked library");
#else
	void* library = dlopen(argv[1], RTLD_NOW);
	if (library == NULL) {
		printf("FAIL: dlopen: %s\n", dlerror());
		return 1;
	}
	sBump = (int (*)(void))dlsym(library, "bump");
	check_all("dlopen()ed library");
#endif
	// the main thread's copy is untouched by the others
	int ok = sBump() == 42;
	printf("%s: main thread TLS\n", ok ? "PASS" : "FAIL");
	sFailures += !ok;
	return sFailures != 0;
}
EOF

failures=0
gcc -shared -fPIC -O2 lib.c -o libsmall.so || exit 2
gcc -O2 -DLINKED test.c -o linked -L. -lsmall -Wl,-rpath,"$work" || exit 2
gcc -O2 test.c -o loader || exit 2
./linked || failures=$((failures + 1))
./loader "$work/libsmall.so" || failures=$((failures + 1))
echo "$failures failures"
exit $((failures != 0))

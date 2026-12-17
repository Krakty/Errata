#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Shared libraries that use the initial-exec TLS model (flagged DF_STATIC_TLS,
# Haiku ticket #13294): linked into a program, linked into a PIE, and loaded
# later with dlopen() by a program that already runs threads. Every thread,
# including those that existed before the dlopen(), must see its own copy
# with the initial value. Needs gcc; run in a writable directory.
set -u
work=$(mktemp -d "$PWD/static-tls.XXXXXX")
cd "$work" || exit 2

cat > lib.c <<'EOF'
__attribute__((tls_model("initial-exec"))) __thread int counter = 41;
__attribute__((tls_model("initial-exec"))) __thread char buffer[100] = "tls";
int bump(void) { return ++counter + (buffer[0] == 't' ? 0 : 1000); }
EOF
cat > other.c <<'EOF'
__attribute__((tls_model("initial-exec"))) __thread long value = 7;
long twice(void) { return value *= 2; }
EOF
cat > linked.c <<'EOF'
#include <pthread.h>
#include <stdio.h>
int bump(void);
static void* run(void* arg) { return (void*)(long)bump(); }
int main(void)
{
	pthread_t thread;
	void* result;
	int first = bump();
	pthread_create(&thread, NULL, run, NULL);
	pthread_join(thread, &result);
	int ok = first == 42 && (long)result == 42 && bump() == 43;
	printf("%s: linked library, main %d, thread %ld\n",
		ok ? "PASS" : "FAIL", first, (long)result);
	return !ok;
}
EOF
cat > loaded.c <<'EOF'
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
static int (*sBump)(void);
static long (*sTwice)(void);
static pthread_barrier_t sLoaded;
static void* early(void* arg)
{
	pthread_barrier_wait(&sLoaded);
	return (void*)(long)(sBump() * 100 + sTwice());
}
static void* late(void* arg) { return (void*)(long)(sBump() * 100 + sTwice()); }
int main(void)
{
	pthread_t earlyThread, lateThread;
	void* earlyResult;
	void* lateResult;
	pthread_barrier_init(&sLoaded, NULL, 2);
	pthread_create(&earlyThread, NULL, early, NULL);
	void* handle = dlopen("./libstatictls.so", RTLD_NOW);
	void* other = dlopen("./libothertls.so", RTLD_NOW);
	if (handle == NULL || other == NULL) {
		printf("FAIL: dlopen: %s\n", dlerror());
		return 1;
	}
	sBump = (int (*)(void))dlsym(handle, "bump");
	sTwice = (long (*)(void))dlsym(other, "twice");
	pthread_barrier_wait(&sLoaded);
	int main1 = sBump();
	long main2 = sTwice();
	pthread_create(&lateThread, NULL, late, NULL);
	pthread_join(earlyThread, &earlyResult);
	pthread_join(lateThread, &lateResult);
	int ok = main1 == 42 && main2 == 14 && (long)earlyResult == 4214
		&& (long)lateResult == 4214 && sBump() == 43;
	printf("%s: dlopen()ed libraries, main %d/%ld, thread from before %ld, "
		"thread from after %ld\n", ok ? "PASS" : "FAIL", main1, main2,
		(long)earlyResult, (long)lateResult);
	return !ok;
}
EOF
failures=0
gcc -shared -fPIC -O2 lib.c -o libstatictls.so || exit 2
gcc -shared -fPIC -O2 other.c -o libothertls.so || exit 2
readelf -d libstatictls.so | grep -q STATIC_TLS || { echo "no DF_STATIC_TLS"; exit 2; }
gcc -O2 linked.c -o linked -L. -lstatictls -Wl,-rpath,"$work" || exit 2
./linked || failures=$((failures + 1))
gcc -O2 -fPIE -pie linked.c -o linked_pie -L. -lstatictls -Wl,-rpath,"$work" \
	|| exit 2
./linked_pie || failures=$((failures + 1))
gcc -O2 loaded.c -o loaded -lpthread || exit 2
./loaded || failures=$((failures + 1))
cd .. && rm -rf "$work"
echo "$failures failures"
exit $((failures != 0))

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
static int (*sGet1)(void);
static int (*sGet2)(void);
static void* run(void* arg) { return (void*)(long)(sGet1() * 10 + sGet2()); }
int main(void)
{
	pthread_t thread;
	void* result;
	void* handle1 = dlopen("./libsmall1.so", RTLD_NOW);
	void* handle2 = dlopen("./libsmall2.so", RTLD_NOW);
	if (handle1 == NULL || handle2 == NULL) {
		printf("FAIL: dlopen: %s\\n", dlerror());
		return 1;
	}
	sGet1 = (int (*)(void))dlsym(handle1, "get1");
	sGet2 = (int (*)(void))dlsym(handle2, "get2");
	int main1 = sGet1() * 10 + sGet2();
	pthread_create(&thread, NULL, run, NULL);
	pthread_join(thread, &result);
	int ok = main1 == 35 && (long)result == 35;
	printf("%s: two small dlopen()ed libraries, main %d, thread %ld\\n",
		ok ? "PASS" : "FAIL", main1, (long)result);
	return !ok;
}

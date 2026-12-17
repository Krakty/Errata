/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * dlopen()s the library given as argument, calls the function given, if
 * any, and dlclose()s it again.
 */

#include <dlfcn.h>
#include <stdio.h>


int
main(int argc, char** argv)
{
	void* handle;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <library> [<function>]\n", argv[0]);
		return 2;
	}

	handle = dlopen(argv[1], RTLD_LAZY | RTLD_LOCAL);
	if (handle == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 1;
	}

	if (argc > 2) {
		int (*function)(void) = (int (*)(void))dlsym(handle, argv[2]);
		if (function == NULL) {
			fprintf(stderr, "dlsym: %s\n", dlerror());
			return 1;
		}
		printf("%s() = %d\n", argv[2], function());
	}
	fflush(stdout);

	if (dlclose(handle) != 0) {
		fprintf(stderr, "dlclose: %s\n", dlerror());
		return 1;
	}

	printf("dlclose done\n");
	return 0;
}

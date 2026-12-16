/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * dlerror() as POSIX and other systems have it: it names the object or
 * symbol, returns NULL when there was no error, and reports an error only
 * once.
 */


#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what, const char* message)
{
	printf("%s: %s (dlerror: %s)\n", condition ? "PASS" : "FAIL", what,
		message != NULL ? message : "NULL");
	if (!condition)
		sFailures++;
}


int
main()
{
	const char* missing = "/boot/home/no_such_library_for_dlerror_test.so";
	const char* bogus = "/tmp/dlerror_test_not_an_elf.so";
	const char* message;
	void* handle;
	int fd;

	dlerror();
	check(dlerror() == NULL, "no pending error at start", NULL);

	handle = dlopen(missing, RTLD_LAZY);
	message = dlerror();
	check(handle == NULL && message != NULL && strstr(message, missing) != NULL,
		"dlopen() of a missing file names the file", message);
	message = dlerror();
	check(message == NULL, "the error is reported only once", message);

	fd = open(bogus, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd >= 0) {
		write(fd, "this is not an ELF file\n", 24);
		close(fd);
	}
	handle = dlopen(bogus, RTLD_LAZY);
	message = dlerror();
	check(handle == NULL && message != NULL && strstr(message, bogus) != NULL,
		"dlopen() of a non-ELF file names the file", message);
	unlink(bogus);

	handle = dlopen("libroot.so", RTLD_LAZY);
	check(handle != NULL, "dlopen(libroot.so) works", dlerror());
	if (handle != NULL) {
		void* symbol = dlsym(handle, "no_such_symbol_for_dlerror_test");
		message = dlerror();
		check(symbol == NULL && message != NULL
				&& strstr(message, "no_such_symbol_for_dlerror_test") != NULL,
			"dlsym() of a missing symbol names the symbol", message);

		symbol = dlsym(handle, "strlen");
		message = dlerror();
		check(symbol != NULL && message == NULL,
			"successful dlsym() leaves no error", message);
		dlclose(handle);
	}

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

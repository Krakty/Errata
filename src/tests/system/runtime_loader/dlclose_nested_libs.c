/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Libraries for test_dlclose_terminators.sh: a library whose terminator
 * dlclose()s a library it dlopen()ed, and then goes on running its own code,
 * as the OpenGL kit's renderer add-ons do when a BGLView goes away.
 *
 * Built with -DDLCLOSE_NESTED_INNER: the library that is dlopen()ed.
 * Built without: the library that dlopen()s it in its initializer and
 * dlclose()s it in its terminator.
 */

#include <dlfcn.h>
#include <string.h>
#include <unistd.h>


#ifdef DLCLOSE_NESTED_INNER

int
dlclose_nested_inner(void)
{
	return 7;
}

#else

static void* sInner;
static volatile int sValue;


static void __attribute__((noinline))
note(const char* message)
{
	write(STDOUT_FILENO, message, strlen(message));
}


static void __attribute__((constructor))
outer_init(void)
{
	sInner = dlopen("libdlc_nested_inner.so", RTLD_LAZY | RTLD_LOCAL);
	if (sInner == NULL)
		note("outer: dlopen of the inner library failed\n");
}


static void __attribute__((destructor))
outer_fini(void)
{
	if (sInner != NULL)
		dlclose(sInner);

	// This code, its data and the function it calls live in this library:
	// it has to stay mapped although the dlclose() above unloaded a library
	// while this one was being unloaded.
	sValue = 42;
	note(sValue == 42 ? "outer terminator finished\n"
		: "outer terminator: bad data\n");
}


int
dlclose_nested_outer(void)
{
	int (*inner)(void) = sInner != NULL
		? (int (*)(void))dlsym(sInner, "dlclose_nested_inner") : NULL;
	return inner != NULL ? inner() : -1;
}

#endif

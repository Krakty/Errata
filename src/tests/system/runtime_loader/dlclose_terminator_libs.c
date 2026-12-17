/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Libraries for test_dlclose_terminators.sh, built from this file with
 * different defines:
 *  DLCLOSE_LEAF: libdlc_leaf.so, a function nobody calls before unloading.
 *  DLCLOSE_DEP:  libdlc_dep.so, needs libdlc_leaf.so; its terminator makes
 *                the first call to the leaf function, so the PLT entry is
 *                bound while the libraries are being unloaded.
 *  DLCLOSE_ROOT: libdlc_root.so, needs libdlc_dep.so; the dlopen()ed root.
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>


#if defined(DLCLOSE_LEAF)

int
dlclose_leaf_value(void)
{
	return 42;
}

#elif defined(DLCLOSE_DEP)

int dlclose_leaf_value(void);

int
dlclose_dep_function(void)
{
	return 1;
}


__attribute__((destructor)) static void
dlclose_dep_terminator(void)
{
	static const char kMessage[] = "dep terminator ran\n";

	if (dlclose_leaf_value() != 42)
		abort();
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
}

#elif defined(DLCLOSE_ROOT)

int dlclose_dep_function(void);

int
dlclose_root_function(void)
{
	return dlclose_dep_function();
}

#endif

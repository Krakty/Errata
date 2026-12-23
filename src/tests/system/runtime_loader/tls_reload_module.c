/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*	A library with thread-local variables for tls_reload_test, which loads
	and unloads it over and over. Its constructor reads them, as the static
	initializers of a C++ library may. tls_reload_ie_module.c builds the same
	with the initial-exec TLS model.
*/


#ifndef TLS_MODEL
#	define TLS_MODEL
#endif

#define GUARD_VALUE	((unsigned long)0x6a09e667f3bcc908ULL)
#define INITIAL_VALUE	0x5eedUL


static __thread TLS_MODEL unsigned long sGuard[8] = {
	GUARD_VALUE, GUARD_VALUE, GUARD_VALUE, GUARD_VALUE,
	GUARD_VALUE, GUARD_VALUE, GUARD_VALUE, GUARD_VALUE
};
static __thread TLS_MODEL unsigned long sValue = INITIAL_VALUE;
static __thread TLS_MODEL char sZeroed[512];

static int sConstructorFailed;


//!	Whether this thread's copy of the variables has the initial contents.
int
tls_reload_is_initial(void)
{
	for (int i = 0; i < 8; i++) {
		if (sGuard[i] != GUARD_VALUE)
			return 0;
	}
	return sValue == INITIAL_VALUE && sZeroed[0] == 0
		&& sZeroed[sizeof(sZeroed) - 1] == 0;
}


void
tls_reload_mark(unsigned long token)
{
	sGuard[3] = token;
	sValue = token;
	sZeroed[0] = (char)(token | 1);
	sZeroed[sizeof(sZeroed) - 1] = (char)(token | 1);
}


//!	Whether this thread's copy holds what tls_reload_mark() put there.
int
tls_reload_is_marked(unsigned long token)
{
	return sGuard[3] == token && sGuard[0] == GUARD_VALUE && sValue == token
		&& sZeroed[0] == (char)(token | 1)
		&& sZeroed[sizeof(sZeroed) - 1] == (char)(token | 1);
}


int
tls_reload_constructor_failed(void)
{
	return sConstructorFailed;
}


__attribute__((constructor)) static void
check_at_load(void)
{
	volatile unsigned long* value = &sValue;
	if (value == 0 || !tls_reload_is_initial())
		sConstructorFailed = 1;
}

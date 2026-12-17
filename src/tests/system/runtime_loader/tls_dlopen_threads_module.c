/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	A library with dynamic TLS for tls_dlopen_threads_test. The test loads
	many copies of it under different names, so that each copy is an image of
	its own with a TLS block of its own.
*/


#define GUARD_VALUE	((unsigned long)0x6a09e667f3bcc908ULL)
#define INITIAL_VALUE	0x5eedUL


static __thread unsigned long sGuard[8] = {
	GUARD_VALUE, GUARD_VALUE, GUARD_VALUE, GUARD_VALUE,
	GUARD_VALUE, GUARD_VALUE, GUARD_VALUE, GUARD_VALUE
};
static __thread unsigned long sValue = INITIAL_VALUE;
static __thread char sZeroed[512];


/*!	Checks this thread's copy of the TLS block, then marks it with \a token.
	The block must hold either its initial contents, or what this thread put
	there before: \a token. Returns 0 if so, 1 otherwise.
*/
int
tls_check_and_mark(unsigned long token)
{
	int failed = 0;

	for (int i = 0; i < 8; i++) {
		if (sGuard[i] != GUARD_VALUE)
			failed = 1;
	}
	if (sValue != INITIAL_VALUE && sValue != token)
		failed = 1;
	if (sZeroed[0] != 0 && sZeroed[0] != (char)token)
		failed = 1;
	if (sZeroed[sizeof(sZeroed) - 1] != 0)
		failed = 1;

	sValue = token;
	sZeroed[0] = (char)token;
	return failed;
}


/*!	Returns whether this thread's copy of the TLS block still has its initial
	contents.
*/
int
tls_is_initial(void)
{
	return sValue == INITIAL_VALUE && sZeroed[0] == 0;
}

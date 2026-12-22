/* SPDX-License-Identifier: MIT */
/*
 * Two versions of lazy_versioned() (see lazy_binding_version.map). A program
 * linked against this library binds to the default version, LAZY_2.
 */


int lazy_versioned_1(void);
int lazy_versioned_2(void);


int
lazy_versioned_1(void)
{
	return 1;
}


int
lazy_versioned_2(void)
{
	return 2;
}


__asm__(".symver lazy_versioned_1, lazy_versioned@LAZY_1");
__asm__(".symver lazy_versioned_2, lazy_versioned@@LAZY_2");

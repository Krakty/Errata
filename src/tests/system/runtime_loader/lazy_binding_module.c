/* SPDX-License-Identifier: MIT */
/*
 * Loaded with dlopen() by lazy_binding_test.c. lazy_late() is not defined
 * anywhere when the module is loaded (RTLD_LAZY): the test loads
 * liblazy_late.so with RTLD_GLOBAL before it calls module_call_late().
 */


int lazy_f10(int x);
int lazy_f87(int x);
int lazy_late(void);
int module_sum(int x);
int module_call_late(void);


int
module_sum(int x)
{
	return lazy_f10(x) + lazy_f87(x);
}


int
module_call_late(void)
{
	return lazy_late();
}

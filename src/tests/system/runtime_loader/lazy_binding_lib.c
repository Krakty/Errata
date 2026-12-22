/* SPDX-License-Identifier: MIT */
/*
 * The library for lazy_binding_test.c. Built twice: liblazy.so with
 * everything, and (with -DLAZY_STUB) a copy without lazy_missing(), which
 * the test program references but only calls when asked to.
 */
#include <stdarg.h>


#define FUNCTION(i) int lazy_f##i(int x) { return x + i; }
#define FUNCTIONS8(i) FUNCTION(i##0) FUNCTION(i##1) FUNCTION(i##2) \
	FUNCTION(i##3) FUNCTION(i##4) FUNCTION(i##5) FUNCTION(i##6) FUNCTION(i##7)
FUNCTIONS8(1) FUNCTIONS8(2) FUNCTIONS8(3) FUNCTIONS8(4) FUNCTIONS8(5)
FUNCTIONS8(6) FUNCTIONS8(7) FUNCTIONS8(8)


/* All argument registers are in use: the binder must preserve them. */
double
lazy_vector_args(double a, double b, double c, double d, double e, double f,
	double g, double h, int i1, int i2, int i3, int i4, int i5, int i6,
	double onStack, int intOnStack)
{
	return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h
		+ 9 * i1 + 10 * i2 + 11 * i3 + 12 * i4 + 13 * i5 + 14 * i6
		+ 15 * onStack + 16 * intOnStack;
}


/* A variadic call passes the number of vector registers used in %al. */
double
lazy_variadic_sum(int count, ...)
{
	va_list list;
	va_start(list, count);
	double sum = 0;
	for (int i = 0; i < count; i++)
		sum += va_arg(list, double);
	va_end(list);
	return sum;
}


/* Calls through this library's own PLT: the program's definition wins. */
int interposed(void);

int
interposed(void)
{
	return 1;
}


int
lazy_call_interposed(void)
{
	return interposed();
}


#ifndef LAZY_STUB
int
lazy_missing(void)
{
	return 42;
}
#endif

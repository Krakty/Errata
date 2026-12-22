/* SPDX-License-Identifier: MIT */
/* Defines the symbol that lazy_binding_module.c binds to after loading. */


int lazy_late(void);


int
lazy_late(void)
{
	return 77;
}

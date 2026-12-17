/* SPDX-License-Identifier: MIT */
/*
 * TLS of a library that is loaded with the program, accessed with the
 * general-dynamic model (-fPIC): runtime_loader puts such TLS into the
 * static TLS block, and __tls_get_addr() takes its fast path for it.
 */


__thread int tls_startup_data = 5;
__thread char tls_startup_bss[4096];
__thread long tls_startup_aligned __attribute__((aligned(64))) = 7;


int* tls_startup_data_address(void);
char* tls_startup_bss_address(void);
long* tls_startup_aligned_address(void);


int*
tls_startup_data_address(void)
{
	return &tls_startup_data;
}


char*
tls_startup_bss_address(void)
{
	return tls_startup_bss;
}


long*
tls_startup_aligned_address(void)
{
	return &tls_startup_aligned;
}

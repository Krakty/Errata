/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


//	tls_reload_module.c with the initial-exec TLS model: needs static TLS.


#define TLS_MODEL	__attribute__((tls_model("initial-exec")))

#include "tls_reload_module.c"

/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef SCHEDULER_PIN_TEST_H
#define SCHEDULER_PIN_TEST_H


#include <Drivers.h>


#define SCHEDULER_PIN_TEST_DEVICE	"misc/scheduler_pin_test"

enum {
	// Pins the calling thread to its CPU and lets it work and sleep in
	// turns until the duration is over (scheduler_pin_test_run).
	// B_BUSY, if the thread is not on the CPU asked for.
	SCHEDULER_PIN_TEST_RUN = B_DEVICE_OP_CODES_END + 1,

	// How many times the thread that runs on this file descriptor has
	// worked so far (int64).
	SCHEDULER_PIN_TEST_GET_PROGRESS
};

struct scheduler_pin_test_run {
	int32		cpu;
	bigtime_t	work;		// CPU time per turn, in microseconds
	bigtime_t	sleep;		// then sleeping for this long, pinned
	bigtime_t	duration;	// at most 60 s
};


#endif	// SCHEDULER_PIN_TEST_H

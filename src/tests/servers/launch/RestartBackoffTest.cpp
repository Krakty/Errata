/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Unit test of the launch_daemon's restart backoff (RestartBackoff.h): a
	service that exits right after its launch is relaunched after 1, 2, 4,
	... 60 s; one that ran for a while, or a reset (an explicit start),
	starts over; the backoff reports when it started and when it capped,
	once each.
*/


#include "RestartBackoff.h"

#include <stdio.h>


static int sFailures = 0;


static void
expect(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


int
main()
{
	RestartBackoff backoff;
	RestartBackoff::Change change;

	expect(!backoff.IsBackingOff(), "a new service isn't backing off");

	static const bigtime_t kExpected[] = { 1, 2, 4, 8, 16, 32, 60, 60, 60 };
	int started = 0;
	int capped = 0;
	bool schedule = true;
	for (size_t i = 0; i < sizeof(kExpected) / sizeof(kExpected[0]); i++) {
		bigtime_t delay = backoff.Exited(100000, &change);
			// exited 0.1 s after the launch
		if (delay != kExpected[i] * 1000000)
			schedule = false;
		if (change == RestartBackoff::kStarted)
			started++;
		if (change == RestartBackoff::kCapped)
			capped++;
	}
	expect(schedule, "quick exits back off 1, 2, 4 ... 60, 60 s");
	expect(started == 1, "the backoff reports its start once");
	expect(capped == 1, "the backoff reports reaching its cap once");

	uint32 generation = backoff.Generation();
	bigtime_t delay = backoff.Exited(RestartBackoff::kStableRunTime, &change);
	expect(delay == 0 && !backoff.IsBackingOff(),
		"a service that ran for 30 s is relaunched right away");
	expect(backoff.Generation() != generation,
		"recovering makes scheduled restarts stale");

	delay = backoff.Exited(100000, &change);
	expect(delay == 1000000 && change == RestartBackoff::kStarted,
		"after recovering, a quick exit starts over at 1 s");

	generation = backoff.Generation();
	backoff.Reset();
	expect(!backoff.IsBackingOff() && backoff.Generation() != generation,
		"an explicit start resets the backoff");
	delay = backoff.Exited(100000, &change);
	expect(delay == 1000000, "after a reset, a quick exit starts over at 1 s");

	printf("%s\n", sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}

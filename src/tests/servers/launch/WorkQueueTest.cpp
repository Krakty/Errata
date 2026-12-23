/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Unit test of the launch_daemon's work queue (WorkQueue.h): work that is
	added while all threads are busy is done later, not dropped; there are
	never more threads than allowed, and none when there is nothing to do;
	an item that is the same as one that waits is not added twice.
*/


#include "WorkQueue.h"

#include <stdio.h>


static int sFailures = 0;
static sem_id sGate = -1;
static int32 sRunning = 0;
static int32 sMostRunning = 0;
static int32 sDone[64];
static int32 sDeleted = 0;


static void
expect(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


class TestItem : public WorkQueue::Item {
public:
	TestItem(int32 index, int32 key)
		:
		fIndex(index),
		fKey(key)
	{
	}

	virtual ~TestItem()
	{
		atomic_add(&sDeleted, 1);
	}

	virtual void Do()
	{
		int32 running = atomic_add(&sRunning, 1) + 1;
		int32 most;
		while ((most = atomic_get(&sMostRunning)) < running) {
			if (atomic_test_and_set(&sMostRunning, running, most) == most)
				break;
		}

		while (acquire_sem(sGate) == B_INTERRUPTED)
			;
		atomic_add(&sDone[fIndex], 1);
		atomic_add(&sRunning, -1);
	}

	virtual bool IsSameAs(const WorkQueue::Item* other) const
	{
		return fKey >= 0 && ((const TestItem*)other)->fKey == fKey;
	}

private:
	int32	fIndex;
	int32	fKey;
};


static bool
wait_for(int32* value, int32 expected)
{
	for (int32 i = 0; i < 500; i++) {
		if (atomic_get(value) == expected)
			return true;
		snooze(10000);
	}
	return false;
}


int
main()
{
	sGate = create_sem(0, "work queue test gate");
	WorkQueue queue("work queue test", 8, 100);

	// 40 items at once: 8 are being done, 32 wait
	int32 added = 0;
	for (int32 i = 0; i < 40; i++) {
		if (queue.Add(new TestItem(i, -1)) == B_OK)
			added++;
	}
	expect(added == 40, "40 items were added while only 8 can be done at a "
		"time");
	expect(wait_for(&sRunning, 8), "8 items are being done");
	snooze(200000);
	expect(atomic_get(&sRunning) == 8 && queue.CountThreads() == 8
		&& queue.CountPending() == 32, "8 threads, 32 items wait");

	// one that is the same as one that waits is not added again, one that
	// is the same as one that is being done is
	expect(queue.Add(new TestItem(40, 1000)) == B_OK
		&& queue.CountPending() == 33, "an item with a key was added");
	expect(queue.Add(new TestItem(41, 1000)) == B_OK
		&& queue.CountPending() == 33 && atomic_get(&sDeleted) == 1,
		"the same item again was not added, and deleted");

	// everything is done in the end
	release_sem_etc(sGate, 41, 0);
	int32 done = 0;
	for (int32 tries = 0; tries < 500 && done != 41; tries++) {
		snooze(10000);
		done = 0;
		for (int32 i = 0; i <= 40; i++) {
			if (atomic_get(&sDone[i]) == 1)
				done++;
		}
	}
	expect(done == 41, "each of the 41 items was done once");
	expect(atomic_get(&sDone[41]) == 0, "the item that was not added was "
		"not done");
	expect(atomic_get(&sMostRunning) == 8, "never more than 8 at a time");

	// no thread stays
	bool idle = false;
	for (int32 tries = 0; tries < 500 && !idle; tries++) {
		snooze(10000);
		idle = queue.CountThreads() == 0 && queue.CountPending() == 0;
	}
	expect(idle && atomic_get(&sDeleted) == 42, "no thread and no item is "
		"left, all items were deleted");

	// and work added then is done again
	release_sem(sGate);
	expect(queue.Add(new TestItem(42, -1)) == B_OK
		&& wait_for(&sDone[42], 1), "an item added to the idle queue was "
		"done");

	// more than may wait
	for (int32 tries = 0; tries < 500 && queue.CountThreads() != 0; tries++)
		snooze(10000);
	added = 0;
	int32 refused = 0;
	for (int32 i = 0; i < 120; i++) {
		status_t status = queue.Add(new TestItem(43, -1));
		if (status == B_OK)
			added++;
		else if (status == B_NO_MEMORY)
			refused++;
	}
	expect(added >= 100 && added <= 108 && added + refused == 120,
		"of 120 items at once, 100 wait and up to 8 are being done; the "
		"others are refused");
	release_sem_etc(sGate, 120, 0);
	expect(wait_for(&sDone[43], added), "those that were added were done");

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	scheduler_starvation_test [--busy-host] [--chatty <n>] [--hogs <n>]
	[seconds [limit-ms]]: threads that use the CPU without a break must not
	be kept from running by threads of the same or a higher priority that
	never earn a penalty.

	Load: eight threads per CPU that work for 1 ms, sleep for 0.6 ms, and so
	on. Such a thread has short bursts, and each sleep is long enough to
	clear what penalty it has, so it keeps its priority, although the eight
	of them could use five CPUs. Threads that often wait briefly for a lock
	or for I/O behave like that.

	Victims:
	- two threads per CPU at B_NORMAL_PRIORITY that never sleep;
	- one such thread at B_LOW_PRIORITY, like the kernel's daemons;
	- a thread that works for 200 ms, sleeps for 50 ms, and so on: it wakes
	  up with the penalty of a thread that uses a lot of CPU time.

	Not a victim: a thread at B_LOWEST_ACTIVE_PRIORITY that never sleeps.
	Threads below B_LOW_PRIORITY are there to use the CPUs nobody else
	wants (the kernel's page scrubber is one), so while the load above is
	running it must not get to run, however long it has waited. The test
	fails if it, or the page scrubber, used more than 1% of a CPU (it gets
	up to 0.5%, when a CPU has nothing else for a moment; a quantum every
	20 ms is 2%).

	Not to be held up: a thread at B_DISPLAY_PRIORITY that sleeps for 1 to
	8 ms, works for 0.1 ms, and so on, like one that draws or handles input.
	What the victims get must not be taken from its response time: the test
	fails if the 99th percentile of its wake-up latency or the worst one is
	above the limits (PROBE_LIMITS below). A third such thread at
	B_NORMAL_PRIORITY is reported only: it has to wait for its turn among
	the load.

	The control: a thread at real-time priority that only sleeps. The
	scheduler never makes it wait, so it is late (CONTROL_LIMITS below)
	only if the kernel is at fault or if the machine did not run when it
	should have, which is what a virtual machine on a busy host looks like
	from the inside. This system has no clock for the time a hypervisor
	took away, so the test cannot tell the two apart, and it does not
	guess: it expects a host that runs the virtual machine without delay,
	and a control thread that is late, or later than 250 us more than
	three times in a run, is a failure. So is a main thread that
	looked late for longer than the limit or for more than 2% of the run,
	and a victim that was reported as running without getting anywhere
	for longer than the limit.

	--busy-host: for a host that is known to be busy (look at its view:
	the time the threads of the virtual CPUs were runnable without
	running). Then a late control thread means that the virtual machine
	was held up, and neither the wake-ups nor the CPU time of the lowest
	priority thread are judged (CPUs that are not run when they should be
	leave gaps): the result says so, "PASS (latency not judged...)". A
	victim that then made no progress for up to four times the limit makes
	the result INCONCLUSIVE instead of FAIL. Without the option none of
	this can end in anything but FAIL.

	The main thread, at B_URGENT_DISPLAY_PRIORITY, looks at them every 25 ms.
	The test fails if a victim made no progress at all for longer than the
	limit (default 250 ms; the scheduler lets a ready thread wait for about
	20 ms), or the sleeping one woke up that much too late. It runs for 15 s
	by default.

	Only time a victim spends ready and waiting for a CPU counts. Not
	counted, as it happens in a virtual machine whose CPUs the host takes
	away and says nothing about the scheduler:
	- an interval after which the victim has made no progress, but is
	  running: it has a CPU that does not execute it (a victim makes
	  progress every 0.1 ms it runs);
	- time during which the main thread did not get to look either,
	  although nothing here has a higher priority. The result names the
	  longest such time, and is INCONCLUSIVE if they add up to more than a
	  fifth of the run.
	Both are counted and reported, and fail the test without --busy-host
	(see above).

	Pinned threads: before that, if the scheduler_pin_test driver is
	installed (src/tests/add-ons/kernel/drivers/scheduler), the
	same with threads that are pinned to CPU 0, which wait in the run queue
	of the CPU instead of the one of its core: eight that work and sleep as
	above, and one victim at B_LOW_PRIORITY that never sleeps. Without the
	driver this part is skipped, and the result says so.

	--chatty and --hogs set the number of threads per CPU of the load (8)
	and of the victims at B_NORMAL_PRIORITY (2). With "--hogs 22" a core has
	more than 25 ready threads per CPU: from 20 on the scheduler no longer
	shortens the quantum of a thread to the maximum latency, and that many
	threads are kept from running that the oldest of them has always waited
	long enough to be chosen before a thread that just woke up. A thread
	chosen for its long wait must not run for its whole quantum (up to
	5 ms) then: the display priority thread waits for it. It still waits
	for one such thread at about every third wake-up, for a base quantum
	(1 ms) and now and then for two, so the limit for the 99th percentile
	of its wake-up latency is 3 ms in this case (CROWDED_LIMIT below), and
	the victims count as load: they get more than half of the CPUs. Each
	of them waits for all the others, so the default limit for their wait
	is 500 ms then.

	Prints PASS, FAIL or INCONCLUSIVE and exits with status 0, 1 or 2.
	INCONCLUSIVE: the load could not be started, or did not use at least
	60% of the CPUs (all of them, or CPU 0 for the pinned threads), so that
	the victims were not put to the test; or the kernel has no thread
	named "page scrubber", so that this check tested nothing.
*/


#include <OS.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <scheduler_pin_test.h>


extern "C" status_t _kern_set_thread_affinity(thread_id id, const void* mask,
	size_t size);


enum {
	kPassed = 0,
	kFailed = 1,
	kInconclusive = 2,
	kSkipped = 3
};

static const int32 kChattyPerCPU = 8;
	// in the pinned case; the other one has sChattyPerCPU
static const bigtime_t kChattyWork = 1000;
static const bigtime_t kChattySleep = 600;
static const bigtime_t kSampleInterval = 25000;

// how much of a CPU the threads below B_LOW_PRIORITY may use while the load
// is running, in 1/1000
static const int32 kMaxIdleClassPermille = 10;

// PROBE_LIMITS: how late the display priority thread may wake up
// (measured with "scheduler_starvation_guard false": 12 to 45 us, with single
// wake-ups up to 0.8 ms late; behind a thread that was chosen for its long
// wait: 370 to 470 us)
static const bigtime_t kMaxProbeLatency99 = 200;
// CROWDED_LIMIT: the same with 20 or more threads per CPU (measured with 8
// and 24: 1.9 ms, a third of the wake-ups 1.0 ms late; 4.7 ms when a thread
// chosen for its long wait runs for its whole quantum)
static const bigtime_t kMaxCrowdedProbeLatency99 = 3000;
static const int32 kCrowdedThreadsPerCPU = 20;
static const bigtime_t kMaxProbeLatency = 20000;
// CONTROL_LIMITS: how late the real-time control thread may wake up, and
// how many times in a run it may be later than kControlLate, which is what
// a host that is not busy at all still does to a virtual machine now and
// then. (Measured on a host on which the virtual CPUs waited for a CPU for
// 0.01 to 0.13% of the time: 99th percentile 12 to 22 us, worst 18 to 89
// us, never later than 250 us; with a kernel that made it wait behind a
// thread chosen for its long wait: 7 to 14 times in 3300 wake-ups, worst
// 0.4 to 1.0 ms. On hosts with a load of 40 to 120 per 72 CPUs: 99th
// percentile 0.2 to 22 ms.)
static const bigtime_t kMaxControlLatency99 = 100;
static const bigtime_t kMaxControlLatency = 10000;
static const bigtime_t kControlLate = 250;
static const int32 kMaxControlLateCount = 3;

// the limit for a victim's wait with 20 or more threads per CPU, unless one
// is given: with 24 victims per CPU each waits for the 23 others, 0.13 s as
// a rule, 0.25 s seen
static const bigtime_t kCrowdedLimit = 500000;
static const int32 kMaxProbeSamples = 65536;

// how much of the run the main thread may miss, in percent: on a busy
// host, and otherwise
static const int32 kMaxMissedPercent = 20;
static const int32 kMaxQuietMissedPercent = 2;

static bool sBusyHost = false;
static int32 sChattyPerCPU = kChattyPerCPU;
static int32 sHogsPerCPU = 2;

static int64 sLoopsPerMillisecond;
static int64 sSleeperDue;
	// when the sleeping victim should have woken up, 0 while it works


static void
loops(int64 count)
{
	volatile uint64 x = 1;
	for (int64 i = 0; i < count; i++)
		x = x * 6364136223846793005ULL + 1;
}


/*!	Uses the CPU for about \a microseconds of CPU time: unlike a loop that
	watches the clock, this takes longer when the thread has to wait for a
	CPU, so that the load does not shrink when the CPUs are busy.
*/
static void
burn(bigtime_t microseconds)
{
	loops(sLoopsPerMillisecond * microseconds / 1000);
}


static void
calibrate()
{
	int64 count = 0;
	bigtime_t end = system_time() + 50000;
	while (system_time() < end) {
		loops(10000);
		count += 10000;
	}
	sLoopsPerMillisecond = count / 50;
}


/*!	Tells how much later than expected the main thread looks again, if that
	is more than one interval: time in which it did not run itself, to be
	left out of what the victims have waited.
*/
static bigtime_t
missed_time(bigtime_t now, bigtime_t previous, bigtime_t& longest,
	bigtime_t& total)
{
	bigtime_t late = now - previous - kSampleInterval;
	if (late <= kSampleInterval)
		return 0;

	if (late > longest)
		longest = late;
	total += late;
	return late;
}


/*!	Whether the thread is on a CPU right now. */
static bool
is_running(thread_id thread)
{
	thread_info info;
	return get_thread_info(thread, &info) == B_OK
		&& info.state == B_THREAD_RUNNING;
}


/*!	Returns the kernel's page scrubber, which has the lowest priority there
	is and work to do whenever there are free pages that are not clear.
*/
static thread_id
find_page_scrubber()
{
	team_info teamInfo;
	int32 teamCookie = 0;
	if (get_next_team_info(&teamCookie, &teamInfo) != B_OK)
		return -1;
		// the first team is the kernel's

	thread_info info;
	int32 cookie = 0;
	while (get_next_thread_info(teamInfo.team, &cookie, &info) == B_OK) {
		if (strcmp(info.name, "page scrubber") == 0)
			return info.thread;
	}
	return -1;
}


static bigtime_t
cpu_time(const thread_id* threads, int32 count)
{
	bigtime_t time = 0;
	for (int32 i = 0; i < count; i++) {
		thread_info info;
		if (get_thread_info(threads[i], &info) == B_OK)
			time += info.user_time + info.kernel_time;
	}
	return time;
}


static bool
start_thread(thread_func function, const char* name, int32 priority,
	void* cookie, thread_id* _thread)
{
	thread_id thread = spawn_thread(function, name, priority, cookie);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		printf("INCONCLUSIVE: starting thread \"%s\": %s\n", name,
			strerror(thread < 0 ? thread : B_ERROR));
		return false;
	}
	*_thread = thread;
	return true;
}


// #pragma mark - threads of the core


static status_t
chatty(void*)
{
	while (true) {
		burn(kChattyWork);
		snooze(kChattySleep);
	}
	return B_OK;
}


static status_t
hog(void* cookie)
{
	int64* progress = (int64*)cookie;
	while (true) {
		burn(100);
		atomic_add64(progress, 1);
	}
	return B_OK;
}


static status_t
sleeper(void* cookie)
{
	int64* progress = (int64*)cookie;
	while (true) {
		// the hogs' way of making progress, so that the main thread sees a
		// stall here as well, should this thread never get to sleep
		for (int32 i = 0; i < 2000; i++) {
			burn(100);
			atomic_add64(progress, 1);
		}

		atomic_set64(&sSleeperDue, system_time() + 50000);
		snooze(50000);
		atomic_set64(&sSleeperDue, 0);
		atomic_add64(progress, 1);
	}
	return B_OK;
}


struct Probe {
	bool		stop;
	bigtime_t	work;
	uint32		seed;
	int32		count;
	bigtime_t	latencies[kMaxProbeSamples];

	thread_id	thread;
	bigtime_t	latency99;
	bigtime_t	worst;
	int32		lateCount;
		// later than kControlLate
};


static status_t
probe(void* cookie)
{
	Probe* probe = (Probe*)cookie;
	uint32 random = probe->seed;
	while (!probe->stop && probe->count < kMaxProbeSamples) {
		random ^= random << 13;
		random ^= random >> 17;
		random ^= random << 5;
		bigtime_t due = system_time() + 1000 + random % 7000;
		snooze_until(due, B_SYSTEM_TIMEBASE);
		probe->latencies[probe->count++] = system_time() - due;
		if (probe->work > 0)
			burn(probe->work);
	}
	return B_OK;
}


static Probe*
start_probe(const char* name, int32 priority, bigtime_t work, uint32 seed)
{
	Probe* data = new Probe;
	data->stop = false;
	data->work = work;
	data->seed = seed;
	data->count = 0;
	if (!start_thread(probe, name, priority, data, &data->thread))
		return NULL;
	return data;
}


static int
compare_times(const void* a, const void* b)
{
	bigtime_t first = *(const bigtime_t*)a;
	bigtime_t second = *(const bigtime_t*)b;
	return first < second ? -1 : first > second ? 1 : 0;
}


/*!	Waits for the probe to end and works out its latencies. */
static void
stop_probe(Probe* data)
{
	data->stop = true;
	status_t result;
	wait_for_thread(data->thread, &result);
	qsort(data->latencies, data->count, sizeof(bigtime_t), compare_times);
	data->latency99 = data->count > 0
		? data->latencies[data->count * 99 / 100] : 0;
	data->worst = data->count > 0 ? data->latencies[data->count - 1] : 0;
	data->lateCount = 0;
	for (int32 i = data->count - 1; i >= 0
			&& data->latencies[i] > kControlLate; i--) {
		data->lateCount++;
	}
}


/*!	The threads are left running: the caller exits. */
static int
run_core_case(int32 cpuCount, int32 seconds, bigtime_t limit)
{
	const int32 normalCount = sHogsPerCPU * cpuCount;
	const int32 victimCount = normalCount + 2;
	const int32 chattyCount = sChattyPerCPU * cpuCount;
	const bool crowded = sChattyPerCPU + sHogsPerCPU >= kCrowdedThreadsPerCPU;
	const bigtime_t maxProbeLatency99
		= crowded ? kMaxCrowdedProbeLatency99 : kMaxProbeLatency99;

	int64* progress = new int64[victimCount];
	int64* last = new int64[victimCount];
	int64* first = new int64[victimCount];
	bigtime_t* lastChange = new bigtime_t[victimCount];
	bigtime_t* longestStall = new bigtime_t[victimCount];
	bigtime_t* excused = new bigtime_t[victimCount];
	const char** names = new const char*[victimCount];
	thread_id* victims = new thread_id[victimCount];
	thread_id* chattyThreads = new thread_id[chattyCount];
	memset(progress, 0, victimCount * sizeof(int64));

	for (int32 i = 0; i < victimCount; i++) {
		bool started;
		if (i < normalCount) {
			names[i] = "normal priority";
			started = start_thread(hog, "hog", B_NORMAL_PRIORITY,
				&progress[i], &victims[i]);
		} else if (i == normalCount) {
			names[i] = "low priority";
			started = start_thread(hog, "low priority hog", B_LOW_PRIORITY,
				&progress[i], &victims[i]);
		} else {
			names[i] = "sleeping";
			started = start_thread(sleeper, "sleeper", B_NORMAL_PRIORITY,
				&progress[i], &victims[i]);
		}
		if (!started)
			return kInconclusive;
	}

	int64 idleProgress = 0;
	thread_id idleClass[2];
	if (!start_thread(hog, "lowest priority hog", B_LOWEST_ACTIVE_PRIORITY,
			&idleProgress, &idleClass[0])) {
		return kInconclusive;
	}
	idleClass[1] = find_page_scrubber();

	// let the victims earn their penalty
	snooze(1000000);

	for (int32 i = 0; i < chattyCount; i++) {
		if (!start_thread(chatty, "chatty", B_NORMAL_PRIORITY, NULL,
				&chattyThreads[i])) {
			return kInconclusive;
		}
	}

	Probe* displayProbe = start_probe("display probe", B_DISPLAY_PRIORITY,
		100, 2463534242u);
	Probe* controlProbe = start_probe("control probe",
		B_REAL_TIME_DISPLAY_PRIORITY, 0, 88675123u);
	Probe* normalProbe = start_probe("normal probe", B_NORMAL_PRIORITY, 100,
		362436069u);
	if (displayProbe == NULL || controlProbe == NULL || normalProbe == NULL)
		return kInconclusive;

	bigtime_t start = system_time();
	bigtime_t chattyStart = cpu_time(chattyThreads, chattyCount);
	bigtime_t idleClassStart[2];
	for (int32 i = 0; i < 2; i++)
		idleClassStart[i] = cpu_time(&idleClass[i], 1);
	for (int32 i = 0; i < victimCount; i++) {
		first[i] = last[i] = atomic_get64(&progress[i]);
		lastChange[i] = start;
		longestStall[i] = 0;
		excused[i] = 0;
	}
	bigtime_t longestExcused = 0;
	bigtime_t latestWakeup = 0;
	bigtime_t longestMissed = 0;
	bigtime_t totalMissed = 0;

	bigtime_t now;
	bigtime_t previous = start;
	bigtime_t lastLook = start;
	while ((now = system_time()) - start < seconds * 1000000LL) {
		bigtime_t missed = missed_time(now, previous, longestMissed,
			totalMissed);
		previous = now;

		for (int32 i = 0; i < victimCount; i++) {
			lastChange[i] += missed;
			int64 current = atomic_get64(&progress[i]);
			if (current != last[i]) {
				last[i] = current;
				lastChange[i] = now;
				excused[i] = 0;
			} else if (is_running(victims[i])) {
				// it has a CPU: not the scheduler's doing
				lastChange[i] += now - lastLook;
				if (lastChange[i] > now)
					lastChange[i] = now;
				excused[i] += now - lastLook;
				if (excused[i] > longestExcused)
					longestExcused = excused[i];
			} else if (now - lastChange[i] > longestStall[i])
				longestStall[i] = now - lastChange[i];
		}
		lastLook = now;

		bigtime_t due = atomic_get64(&sSleeperDue);
		if (due != 0 && now - due - missed > latestWakeup)
			latestWakeup = now - due - missed;

		snooze(kSampleInterval);
	}

	double elapsed = (now - start) / 1e6;
	double load = (cpu_time(chattyThreads, chattyCount) - chattyStart) / 1e6
		/ elapsed;
	bigtime_t idleClassTime[2];
	for (int32 i = 0; i < 2; i++)
		idleClassTime[i] = cpu_time(&idleClass[i], 1) - idleClassStart[i];

	stop_probe(displayProbe);
	stop_probe(controlProbe);
	stop_probe(normalProbe);

	bool failed = false;
	bool disturbed = false;
	// The control thread is late if the kernel made it wait or if the
	// machine was not run. Only on a host that is known to be busy it is
	// taken to tell that the virtual machine was held up: then, or if it
	// is late (99th percentile) by more than 40% of what the display
	// priority thread saw, the wake-ups are not judged. Behind a thread
	// that was chosen for its long wait that one is 4 to 30 times later
	// than the control.
	const bool controlLate = controlProbe->latency99 > kMaxControlLatency99
		|| controlProbe->worst > kMaxControlLatency
		|| controlProbe->lateCount > kMaxControlLateCount;
	if (controlLate && !sBusyHost) {
		printf("real-time (control) thread woke up late: 99th percentile "
			"%lld us (limit %lld), worst %lld us (limit %lld), %d times "
			"later than %lld us (limit %d). Nothing in this system makes "
			"it wait: either the kernel did, or the machine was not run "
			"(a virtual machine on a busy host; this system cannot see "
			"that, the host can). Use --busy-host only if the host says "
			"so.\n", (long long)controlProbe->latency99,
			(long long)kMaxControlLatency99, (long long)controlProbe->worst,
			(long long)kMaxControlLatency, (int)controlProbe->lateCount,
			(long long)kControlLate, (int)kMaxControlLateCount);
		failed = true;
	}
	const bool heldUp = controlLate && sBusyHost;
	const bool late99 = displayProbe->latency99 > maxProbeLatency99;
	const bool lateWorst = displayProbe->worst > kMaxProbeLatency;
	if (!heldUp && (lateWorst || (late99 && (!sBusyHost
			|| controlProbe->latency99 * 5 <= displayProbe->latency99 * 2)))) {
		printf("display priority thread woke up late: 99th percentile "
			"%lld us, worst %lld us\n", (long long)displayProbe->latency99,
			(long long)displayProbe->worst);
		failed = true;
	} else if (late99 || lateWorst)
		disturbed = true;

	for (int32 i = 0; i < 2; i++) {
		if (idleClassTime[i] * 1000 <= (now - start) * kMaxIdleClassPermille)
			continue;
		if (heldUp) {
			// CPUs that are not run when they should be leave gaps
			disturbed = true;
			continue;
		}
		printf("%s ran for %.3f s while the CPUs were busy\n",
			i == 0 ? "lowest priority thread" : "page scrubber",
			idleClassTime[i] / 1e6);
		failed = true;
	}

	// A victim that stood still for up to four times the limit while the
	// control thread was late, too, proves nothing: without the guard the
	// victims do not run for seconds.
	bool heldUpStall = false;
	bigtime_t longestNormal = 0;
	for (int32 i = 0; i < victimCount; i++) {
		if (longestStall[i] > limit) {
			printf("%s thread %d: no progress for %.3f s\n", names[i],
				(int)i, longestStall[i] / 1e6);
			if (heldUp && longestStall[i] <= 4 * limit)
				heldUpStall = true;
			else
				failed = true;
		}
		if (i < normalCount && longestStall[i] > longestNormal)
			longestNormal = longestStall[i];
	}
	if (latestWakeup > limit) {
		printf("sleeping thread woke up %.3f s late\n", latestWakeup / 1e6);
		if (heldUp && latestWakeup <= 4 * limit)
			heldUpStall = true;
		else
			failed = true;
	}

	// what a busy host explains, and nothing else does
	if (!sBusyHost) {
		if (longestMissed > limit || totalMissed * 100
				> (now - start) * kMaxQuietMissedPercent) {
			printf("the main thread, at B_URGENT_DISPLAY_PRIORITY, did not "
				"run for %.3f s in all, %.3f s at a time\n",
				totalMissed / 1e6, longestMissed / 1e6);
			failed = true;
		}
		if (longestExcused > limit) {
			printf("a thread was running for %.3f s without making "
				"progress\n", longestExcused / 1e6);
			failed = true;
		}
	}

	int64 normalProgress = 0;
	for (int32 i = 0; i < normalCount; i++)
		normalProgress += last[i] - first[i];

	const char* text = failed ? "FAIL" : "PASS";
	int result = failed ? kFailed : kPassed;
	if (sBusyHost
		&& totalMissed * 100 > (now - start) * kMaxMissedPercent) {
		text = "INCONCLUSIVE (the test itself did not get to run)";
		result = kInconclusive;
	} else if (!failed && heldUpStall) {
		text = "INCONCLUSIVE (the virtual machine was held up)";
		result = kInconclusive;
	} else if (!failed && load + (crowded
			? normalProgress * 100e-6 / elapsed : 0) < 0.6 * cpuCount) {
		text = "INCONCLUSIVE (too little load)";
		result = kInconclusive;
	}

	if (result == kPassed && idleClass[1] < 0) {
		text = "INCONCLUSIVE (no page scrubber thread found)";
		result = kInconclusive;
	}

	if (result == kPassed && disturbed) {
		// the victims were not held up, and that is what the test is for
		// (only with --busy-host)
		text = "PASS (latency not judged, the virtual machine was held up)";
	}

	printf("%s: %d CPUs, %d s, %d and %d threads per CPU, the load used "
		"%.2f CPUs; longest time "
		"without progress: normal priority %.3f s, low priority %.3f s, "
		"sleeping %.3f s; latest wake-up %.3f s; normal priority threads "
		"got %.2f CPUs; lowest priority thread %.3f s, page scrubber "
		"%.3f s of CPU time; wake-ups, 99th percentile and worst: display "
		"priority %lld and %lld us, real-time (control) %lld and %lld us, "
		"normal priority %lld and %lld us; control later than %lld us: %d "
		"times; not counted, as the main thread "
		"did not run either: %.3f s, at most %.3f s at a time; running "
		"without progress: at most %.3f s; judged as on a %s host\n",
		text, (int)cpuCount, (int)seconds, (int)sChattyPerCPU,
		(int)sHogsPerCPU, load, longestNormal / 1e6,
		longestStall[normalCount] / 1e6, longestStall[normalCount + 1] / 1e6,
		latestWakeup / 1e6, normalProgress * 100e-6 / elapsed,
		idleClassTime[0] / 1e6, idleClassTime[1] / 1e6,
		(long long)displayProbe->latency99, (long long)displayProbe->worst,
		(long long)controlProbe->latency99, (long long)controlProbe->worst,
		(long long)normalProbe->latency99, (long long)normalProbe->worst,
		(long long)kControlLate, (int)controlProbe->lateCount,
		totalMissed / 1e6, longestMissed / 1e6, longestExcused / 1e6,
		sBusyHost ? "busy" : "quiet");
	return result;
}


// #pragma mark - threads pinned to a CPU


struct pinned_thread {
	int			fd;
	bigtime_t	work;
	bigtime_t	sleep;
	bigtime_t	duration;
	status_t	error;
};


static status_t
pinned(void* cookie)
{
	pinned_thread* self = (pinned_thread*)cookie;

	// more than any CPUSet: the kernel takes its size from the front
	uint32 mask[64];
	memset(mask, 0, sizeof(mask));
	mask[0] = 1;
	_kern_set_thread_affinity(find_thread(NULL), mask, sizeof(mask));
		// fails with a single CPU

	scheduler_pin_test_run run;
	run.cpu = 0;
	run.work = self->work;
	run.sleep = self->sleep;
	run.duration = self->duration;

	// A core's threads run on any of its CPUs: try until this is CPU 0.
	bigtime_t giveUp = system_time() + 5000000;
	do {
		if (ioctl(self->fd, SCHEDULER_PIN_TEST_RUN, &run, sizeof(run)) == 0)
			return B_OK;
		self->error = errno;
		snooze(1000);
	} while (self->error == B_BUSY && system_time() < giveUp);

	return self->error;
}


static int
run_pinned_case(int32 seconds, bigtime_t limit)
{
	const char* path = "/dev/" SCHEDULER_PIN_TEST_DEVICE;
	const int32 count = kChattyPerCPU + 1;
		// the last one is the victim
	pinned_thread threads[count];
	thread_id ids[count];

	for (int32 i = 0; i < count; i++) {
		threads[i].fd = open(path, O_RDWR);
		if (threads[i].fd < 0) {
			printf("SKIPPED: pinned threads: %s: %s\n", path,
				strerror(errno));
			return kSkipped;
		}
		bool victim = i == count - 1;
		threads[i].work = victim ? 100 : kChattyWork;
		threads[i].sleep = victim ? 0 : kChattySleep;
		threads[i].duration = seconds * 1000000LL + (victim ? 2000000 : 0);
		threads[i].error = B_OK;
	}

	// the victim first, to earn its penalty
	pinned_thread& victim = threads[count - 1];
	if (!start_thread(pinned, "pinned hog", B_LOW_PRIORITY, &victim,
			&ids[count - 1])) {
		return kInconclusive;
	}
	snooze(2000000);
	for (int32 i = 0; i < count - 1; i++) {
		if (!start_thread(pinned, "pinned chatty", B_NORMAL_PRIORITY,
				&threads[i], &ids[i])) {
			return kInconclusive;
		}
	}
	snooze(200000);

	bigtime_t start = system_time();
	bigtime_t chattyStart = cpu_time(ids, count - 1);
	int64 last = 0;
	ioctl(victim.fd, SCHEDULER_PIN_TEST_GET_PROGRESS, &last, sizeof(last));
	int64 first = last;
	bigtime_t lastChange = start;
	bigtime_t longestStall = 0;
	bigtime_t longestMissed = 0;
	bigtime_t totalMissed = 0;
	bigtime_t excused = 0;
	bigtime_t longestExcused = 0;

	// the load ends with the duration given to it: stop looking before
	bigtime_t now;
	bigtime_t previous = start;
	bigtime_t lastLook = start;
	while ((now = system_time()) - start < (seconds - 1) * 1000000LL) {
		lastChange += missed_time(now, previous, longestMissed, totalMissed);
		previous = now;

		int64 current = last;
		ioctl(victim.fd, SCHEDULER_PIN_TEST_GET_PROGRESS, &current,
			sizeof(current));
		if (current != last) {
			last = current;
			lastChange = now;
			excused = 0;
		} else if (is_running(ids[count - 1])) {
			// it has a CPU: not the scheduler's doing
			lastChange += now - lastLook;
			if (lastChange > now)
				lastChange = now;
			excused += now - lastLook;
			if (excused > longestExcused)
				longestExcused = excused;
		} else if (now - lastChange > longestStall)
			longestStall = now - lastChange;
		lastLook = now;

		snooze(kSampleInterval);
	}

	double elapsed = (now - start) / 1e6;
	double load = (cpu_time(ids, count - 1) - chattyStart) / 1e6 / elapsed;

	int result = longestStall > limit ? kFailed : kPassed;
	if (!sBusyHost && (longestExcused > limit || longestMissed > limit
			|| totalMissed * 100 > (now - start) * kMaxQuietMissedPercent)) {
		// only a busy host explains these, see run_core_case()
		printf("pinned: the main thread did not run for %.3f s in all, "
			"%.3f s at a time; the low priority thread was running for "
			"%.3f s without making progress\n", totalMissed / 1e6,
			longestMissed / 1e6, longestExcused / 1e6);
		result = kFailed;
	}
	for (int32 i = 0; i < count; i++) {
		status_t status;
		wait_for_thread(ids[i], &status);
		close(threads[i].fd);
		if (status != B_OK) {
			printf("INCONCLUSIVE: pinned thread %d: %s\n", (int)i,
				strerror(status));
			result = kInconclusive;
		}
	}
	const char* text = result == kPassed ? "PASS" : result == kFailed
		? "FAIL" : "INCONCLUSIVE";
	if (result != kInconclusive && sBusyHost
		&& totalMissed * 100 > (now - start) * kMaxMissedPercent) {
		text = "INCONCLUSIVE (the test itself did not get to run)";
		result = kInconclusive;
	} else if (result == kPassed && load < 0.6) {
		text = "INCONCLUSIVE (too little load)";
		result = kInconclusive;
	}

	printf("%s: pinned to CPU 0, %d s, the load used %.2f CPUs; longest "
		"time without progress: %.3f s; the low priority thread got %.2f "
		"CPUs; not counted, as the main thread did not run either: %.3f s, "
		"at most %.3f s at a time\n",
		text, (int)seconds - 1, load, longestStall / 1e6,
		(last - first) * 100e-6 / elapsed, totalMissed / 1e6,
		longestMissed / 1e6);
	return result;
}


int
main(int argc, char** argv)
{
	int32 seconds = 15;
	bigtime_t limit = -1;
	bool usage = false;
	int32 positional = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--busy-host") == 0)
			sBusyHost = true;
		else if (strcmp(argv[i], "--chatty") == 0 && i + 1 < argc)
			sChattyPerCPU = atoi(argv[++i]);
		else if (strcmp(argv[i], "--hogs") == 0 && i + 1 < argc)
			sHogsPerCPU = atoi(argv[++i]);
		else if (argv[i][0] == '-')
			usage = true;
		else if (positional++ == 0)
			seconds = atoi(argv[i]);
		else
			limit = atoi(argv[i]) * 1000LL;
	}
	if (limit < 0) {
		limit = sChattyPerCPU + sHogsPerCPU >= kCrowdedThreadsPerCPU
			? kCrowdedLimit : 250 * 1000LL;
	}
	if (usage || seconds < 3 || sChattyPerCPU < 1 || sHogsPerCPU < 1
		|| sChattyPerCPU > 64 || sHogsPerCPU > 64) {
		fprintf(stderr, "usage: %s [--busy-host] [--chatty <threads per "
			"CPU>] [--hogs <threads per CPU>] [seconds [limit-ms]], 3 s or "
			"more, 1 to 64 threads\n", argv[0]);
		return kInconclusive;
	}

	system_info info;
	get_system_info(&info);

	set_thread_priority(find_thread(NULL), B_URGENT_DISPLAY_PRIORITY);
	calibrate();

	int pinnedResult = run_pinned_case(seconds, limit);
	fflush(stdout);
	int coreResult = run_core_case(info.cpu_count, seconds, limit);
	fflush(stdout);

	// not waiting for the threads: the victims may not get to run
	if (pinnedResult == kFailed || coreResult == kFailed)
		exit(kFailed);
	if (pinnedResult == kInconclusive || coreResult == kInconclusive)
		exit(kInconclusive);
	exit(kPassed);
}

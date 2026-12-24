/*
 * Copyright 2013, Paweł Dziepak, pdziepak@quarnos.org.
 * Distributed under the terms of the MIT License.
 */


#include "scheduler_cpu.h"

#include <util/AutoLock.h>

#include <algorithm>

#include "scheduler_thread.h"


namespace Scheduler {


CPUEntry* gCPUEntries;

CoreEntry* gCoreEntries;
CoreLoadHeap gCoreLoadHeap;
CoreLoadHeap gCoreHighLoadHeap;
rw_spinlock gCoreHeapsLock = B_RW_SPINLOCK_INITIALIZER;
int32 gCoreCount;

PackageEntry* gPackageEntries;
IdlePackageList gIdlePackageList;
rw_spinlock gIdlePackageLock = B_RW_SPINLOCK_INITIALIZER;
int32 gPackageCount;


}	// namespace Scheduler

using namespace Scheduler;


class Scheduler::DebugDumper {
public:
	static	void		DumpCPURunQueue(CPUEntry* cpu);
	static	void		DumpCoreRunQueue(CoreEntry* core);
	static	void		DumpCoreLoadHeapEntry(CoreEntry* core);
	static	void		DumpIdleCoresInPackage(PackageEntry* package);

private:
	struct CoreThreadsData {
			CoreEntry*	fCore;
			int32		fLoad;
	};

	static	void		_AnalyzeCoreThreads(Thread* thread, void* data);
};


// A ready thread that has been waiting for this many times the maximum
// latency of the scheduler mode is run regardless of its priority (see
// CPUEntry::ChooseNextThread()).
const int32 kStarvationLatencyFactor = 4;

// How far a thread is looked for its place in a core's list of waiting
// threads, when it is neither the newest nor the oldest.
const int32 kMaxWaitingListSteps = 16;

static CPUPriorityHeap sDebugCPUHeap;
static CoreLoadHeap sDebugCoreHeap;


void
ThreadRunQueue::Dump() const
{
	ThreadRunQueue::ConstIterator iterator = GetConstIterator();
	if (!iterator.HasNext())
		kprintf("Run queue is empty.\n");
	else {
		kprintf("thread      id      priority penalty  name\n");
		while (iterator.HasNext()) {
			ThreadData* threadData = iterator.Next();
			Thread* thread = threadData->GetThread();

			kprintf("%p  %-7" B_PRId32 " %-8" B_PRId32 " %-8" B_PRId32 " %s\n",
				thread, thread->id, thread->priority,
				thread->priority - threadData->GetEffectivePriority(),
				thread->name);
		}
	}
}


CPUEntry::CPUEntry()
	:
	fLoad(0),
	fMeasureActiveTime(0),
	fMeasureTime(0),
	fUpdateLoadEvent(false),
	fRunsStarvingThread(false),
	fThreadPreempts(0)
{
	B_INITIALIZE_RW_SPINLOCK(&fSchedulerModeLock);
	B_INITIALIZE_SPINLOCK(&fQueueLock);
}


void
CPUEntry::Init(int32 id, CoreEntry* core)
{
	fCPUNumber = id;
	fCore = core;
}


void
CPUEntry::Start()
{
	fLoad = 0;
	fCore->AddCPU(this);
}


void
CPUEntry::Stop()
{
	cpu_ent* entry = &gCPU[fCPUNumber];

	// get rid of irqs
	SpinLocker locker(entry->irqs_lock);
	irq_assignment* irq = entry->irqs.First();
	while (irq != NULL) {
		locker.Unlock();

		assign_io_interrupt_to_cpu(irq->irq, -1);

		locker.Lock();
		irq = entry->irqs.First();
	}
	locker.Unlock();
}


/*!	Adds \a thread to the list of waiting threads, which is ordered by the
	time since which they have been waiting. Most threads have just become
	ready and go to the end. One that was preempted has kept its time: if it
	is not the oldest, its place is searched from the end, but not for long,
	as this happens with the run queue locked. Put too far back in the list,
	the thread is merely found later, when the ones before it have run or
	have become the oldest themselves.
*/
static void
add_waiting_thread(WaitingThreadList& list, ThreadData* thread)
{
	// Threads below B_LOW_PRIORITY are meant to run when nothing else wants
	// the CPU, like the kernel's page scrubber: they are not in the list,
	// so nobody waits for them however long they have been waiting. This
	// goes by the priority the thread was given, not by what its penalty
	// has made of it.
	const bool guarded = thread->GetPriority() >= B_LOW_PRIORITY;
	thread->SetInWaitingList(guarded);
	if (!guarded)
		return;

	const bigtime_t since = thread->WaitingSince();

	ThreadData* previous = list.Tail();
	if (previous == NULL || previous->WaitingSince() <= since) {
		list.Add(thread);
		return;
	}

	if (list.Head()->WaitingSince() >= since) {
		list.Add(thread, false);
		return;
	}

	for (int32 i = 0; i < kMaxWaitingListSteps; i++) {
		previous = list.GetPrevious(previous);
		if (previous->WaitingSince() <= since)
			break;
	}
	list.InsertAfter(previous, thread);
}


static inline void
remove_waiting_thread(WaitingThreadList& list, ThreadData* thread)
{
	if (thread->IsInWaitingList()) {
		list.Remove(thread);
		thread->SetInWaitingList(false);
	}
}


void
CPUEntry::PushFront(ThreadData* thread, int32 priority)
{
	SCHEDULER_ENTER_FUNCTION();
	fRunQueue.PushFront(thread, priority);
	add_waiting_thread(fWaitingThreads, thread);
}


void
CPUEntry::PushBack(ThreadData* thread, int32 priority)
{
	SCHEDULER_ENTER_FUNCTION();
	fRunQueue.PushBack(thread, priority);
	add_waiting_thread(fWaitingThreads, thread);
}


void
CPUEntry::Remove(ThreadData* thread)
{
	SCHEDULER_ENTER_FUNCTION();
	ASSERT(thread->IsEnqueued());
	thread->SetDequeued();
	fRunQueue.Remove(thread);
	remove_waiting_thread(fWaitingThreads, thread);
}


ThreadData*
CoreEntry::PeekThread() const
{
	SCHEDULER_ENTER_FUNCTION();
	return fRunQueue.PeekMaximum();
}


static inline bool
is_starving(const ThreadData* thread, bigtime_t now)
{
	return now - thread->WaitingSince()
		>= gCurrentMode->maximum_latency * kStarvationLatencyFactor;
}


/*!	Returns the thread of the highest priority in the run queue of the core
	that may run on \a cpu. The core's threads may run on all of its CPUs,
	except those with a CPU mask that has only some of them, which the
	other CPUs of the core have to leave alone.
	The run queue must be locked.
*/
ThreadData*
CoreEntry::PeekThread(int32 cpu) const
{
	SCHEDULER_ENTER_FUNCTION();

	ThreadData* thread = fRunQueue.PeekMaximum();
	if (thread == NULL || fCPUCount <= 1 || thread->MayRunOn(cpu))
		return thread;

	ThreadRunQueue::ConstIterator iterator = fRunQueue.GetConstIterator();
	while (iterator.HasNext()) {
		thread = iterator.Next();
		if (thread->MayRunOn(cpu))
			return thread;
	}
	return NULL;
}


/*!	Returns the thread that has been waiting in the run queue of the core
	for longest and may run on \a cpu, if that is too long, \c NULL
	otherwise.
	The run queue must be locked.
*/
ThreadData*
CoreEntry::PeekStarvingThread(bigtime_t now, int32 cpu) const
{
	SCHEDULER_ENTER_FUNCTION();

	ThreadData* thread = fWaitingThreads.Head();
	while (thread != NULL && is_starving(thread, now)) {
		if (fCPUCount <= 1 || thread->MayRunOn(cpu))
			return thread;
		thread = fWaitingThreads.GetNext(thread);
	}
	return NULL;
}


/*!	The same for the threads pinned to this CPU. */
ThreadData*
CPUEntry::PeekStarvingThread(bigtime_t now) const
{
	SCHEDULER_ENTER_FUNCTION();

	ThreadData* thread = fWaitingThreads.Head();
	if (thread == NULL || !is_starving(thread, now))
		return NULL;
	return thread;
}


ThreadData*
CPUEntry::PeekThread() const
{
	SCHEDULER_ENTER_FUNCTION();
	return fRunQueue.PeekMaximum();
}


ThreadData*
CPUEntry::PeekIdleThread() const
{
	SCHEDULER_ENTER_FUNCTION();
	return fRunQueue.GetHead(B_IDLE_PRIORITY);
}


void
CPUEntry::UpdatePriority(int32 priority)
{
	SCHEDULER_ENTER_FUNCTION();

	ASSERT(!gCPU[fCPUNumber].disabled);

	int32 oldPriority = CPUPriorityHeap::GetKey(this);
	if (oldPriority == priority)
		return;
	fCore->CPUHeap()->ModifyKey(this, priority);

	if (oldPriority == B_IDLE_PRIORITY)
		fCore->CPUWakesUp(this);
	else if (priority == B_IDLE_PRIORITY)
		fCore->CPUGoesIdle(this);
}


void
CPUEntry::ComputeLoad()
{
	SCHEDULER_ENTER_FUNCTION();

	ASSERT(gTrackCPULoad);
	ASSERT(!gCPU[fCPUNumber].disabled);
	ASSERT(fCPUNumber == smp_get_current_cpu());

	int oldLoad = compute_load(fMeasureTime, fMeasureActiveTime, fLoad,
			system_time());
	if (oldLoad < 0)
		return;

	if (fLoad > kVeryHighLoad)
		gCurrentMode->rebalance_irqs(false);
}


ThreadData*
CPUEntry::ChooseNextThread(ThreadData* oldThread, bool putAtBack)
{
	SCHEDULER_ENTER_FUNCTION();

	int32 oldPriority = -1;
	if (oldThread != NULL)
		oldPriority = oldThread->GetEffectivePriority();

	CPURunQueueLocker cpuLocker(this);

	ThreadData* pinnedThread = fRunQueue.PeekMaximum();
	int32 pinnedPriority = -1;
	if (pinnedThread != NULL)
		pinnedPriority = pinnedThread->GetEffectivePriority();

	CoreRunQueueLocker coreLocker(fCore);

	ThreadData* sharedThread = fCore->PeekThread(fCPUNumber);
	if (sharedThread == NULL && pinnedThread == NULL && oldThread == NULL)
		return NULL;

	int32 sharedPriority = -1;
	if (sharedThread != NULL)
		sharedPriority = sharedThread->GetEffectivePriority();

	int32 rest = std::max(pinnedPriority, sharedPriority);

	// The run queues are in strict priority order, and a thread's penalty
	// lowers its priority below that of other threads of the same static
	// priority. Threads that keep the CPUs of a core busy without being
	// penalised themselves (running briefly and sleeping, or starting new
	// threads all the time) would keep all others from running for as long
	// as they go on. So a thread that has waited for too long gets its turn
	// now, whatever its priority. It runs at its own priority: a higher
	// priority thread that becomes ready after this choice preempts it, and
	// it keeps its claim until it has used up a quantum. A higher priority
	// thread that is ready already waits until then, for at most a quantum,
	// as it cannot be told from the ones that caused the long wait.
	// Every other choice goes by priority, and so does one while a real-time
	// thread is ready.
	// One thread can be told: the one that has just become ready and made
	// this CPU reschedule (ThreadPreempts()). It is not the one to pay with
	// its response time: the choice it caused goes by priority, and the
	// thread that has waited is taken at the next one, when that thread
	// blocks or has used up its quantum. Only a thread that has waited for
	// twice as long by then does not let the newcomer pass, so that
	// wake-ups cannot hold it up forever.
	// That is where wake-ups stop counting, not how long a thread waits at
	// most: only one waiting thread is taken per choice, the oldest one
	// first, and never at two choices in a row. A thread with n threads of
	// its core (or pinned to its CPU) that have waited longer is run
	// after about
	//   8 * maximum latency + n * (base quantum + Q) / CPUs of the core,
	// where the base quantum is what a thread chosen here gets at most
	// (StartQuantumTimer()) and Q is the quantum of the thread chosen by
	// priority in between: the longest one of the mode at most (5 ms in
	// low latency mode, 20 ms in power saving mode), less when that
	// thread blocks first. So the wait grows with the number of threads
	// that are kept from running; with a handful of them it stays close
	// to the first term.
	// This is not an upper bound for one case: the base quantum limits a
	// turn of the thread chosen here, not the turns it takes. When it is
	// preempted before that timer fires it keeps its place at the head of
	// the waiting threads with what is left of its own quantum, and is
	// chosen again at the next choice it is eligible for. Such a thread
	// can so take several turns, each followed by a thread chosen by
	// priority, until its own quantum is used up, and the n threads
	// behind it wait that much longer.
	const bool preempted = atomic_get_and_set(&fThreadPreempts, 0) != 0;
	if (gStarvationGuard && !fRunsStarvingThread
		&& std::max(oldPriority, rest) < B_FIRST_REAL_TIME_PRIORITY) {
		bigtime_t now = system_time();
		if (preempted) {
			now -= gCurrentMode->maximum_latency
				* kStarvationLatencyFactor;
		}
		ThreadData* pinnedStarving = PeekStarvingThread(now);
		ThreadData* starving = fCore->PeekStarvingThread(now,
			fCPUNumber);
		if (pinnedStarving != NULL && (starving == NULL
				|| pinnedStarving->WaitingSince()
					< starving->WaitingSince())) {
			fRunsStarvingThread = true;
			coreLocker.Unlock();
			Remove(pinnedStarving);
			return pinnedStarving;
		}
		if (starving != NULL) {
			fRunsStarvingThread = true;
			fCore->Remove(starving);
			return starving;
		}
	}
	fRunsStarvingThread = false;

	if (oldPriority > rest || (!putAtBack && oldPriority == rest))
		return oldThread;

	if (sharedPriority > pinnedPriority) {
		fCore->Remove(sharedThread);
		return sharedThread;
	}

	coreLocker.Unlock();

	Remove(pinnedThread);
	return pinnedThread;
}


void
CPUEntry::TrackActivity(ThreadData* oldThreadData, ThreadData* nextThreadData)
{
	SCHEDULER_ENTER_FUNCTION();

	cpu_ent* cpuEntry = &gCPU[fCPUNumber];

	Thread* oldThread = oldThreadData->GetThread();
	if (!thread_is_idle_thread(oldThread)) {
		bigtime_t active
			= (oldThread->kernel_time - cpuEntry->last_kernel_time)
				+ (oldThread->user_time - cpuEntry->last_user_time);

		WriteSequentialLocker locker(cpuEntry->active_time_lock);
		cpuEntry->active_time += active;
		locker.Unlock();

		fMeasureActiveTime += active;
		fCore->IncreaseActiveTime(active);

		oldThreadData->UpdateActivity(active);
	}

	if (gTrackCPULoad) {
		if (!cpuEntry->disabled)
			ComputeLoad();
		_RequestPerformanceLevel(nextThreadData);
	}

	Thread* nextThread = nextThreadData->GetThread();
	if (!thread_is_idle_thread(nextThread)) {
		cpuEntry->last_kernel_time = nextThread->kernel_time;
		cpuEntry->last_user_time = nextThread->user_time;

		nextThreadData->SetLastInterruptTime(cpuEntry->interrupt_time);
	}
}


void
CPUEntry::StartQuantumTimer(ThreadData* thread, bool wasPreempted)
{
	cpu_ent* cpu = &gCPU[ID()];

	if (!wasPreempted || fUpdateLoadEvent)
		cancel_timer(&cpu->quantum_timer);
	fUpdateLoadEvent = false;

	if (!thread->IsIdle()) {
		bigtime_t quantum = thread->GetQuantumLeft();
		// A thread that was chosen for its long wait runs for a base
		// quantum at most. Its own quantum can be several times that (it
		// is not shortened to the maximum latency when the core has 20 or
		// more threads per CPU, see ThreadData::ComputeQuantum()), and the
		// threads that were ready when it was chosen, some of a higher
		// priority, wait until it is over. The timer ends its quantum:
		// what is left of it comes back as stolen time, a minimal quantum
		// at a time (ThreadData::GetQuantumLeft()).
		if (fRunsStarvingThread)
			quantum = std::min(quantum, gCurrentMode->base_quantum);
		add_timer(&cpu->quantum_timer, &CPUEntry::_RescheduleEvent, quantum,
			B_ONE_SHOT_RELATIVE_TIMER);
	} else if (gTrackCoreLoad) {
		add_timer(&cpu->quantum_timer, &CPUEntry::_UpdateLoadEvent,
			kLoadMeasureInterval * 2, B_ONE_SHOT_RELATIVE_TIMER);
		fUpdateLoadEvent = true;
	}
}


void
CPUEntry::_RequestPerformanceLevel(ThreadData* threadData)
{
	SCHEDULER_ENTER_FUNCTION();

	if (gCPU[fCPUNumber].disabled) {
		decrease_cpu_performance(kCPUPerformanceScaleMax);
		return;
	}

	int32 load = std::min(std::max(threadData->GetLoad(), fCore->GetLoad()), kMaxLoad);
	ASSERT_PRINT(load >= 0 && load <= kMaxLoad, "load is out of range %"
		B_PRId32 " (max of %" B_PRId32 " %" B_PRId32 ")", load,
		threadData->GetLoad(), fCore->GetLoad());

	if (load < kTargetLoad) {
		int32 delta = kTargetLoad - load;

		delta *= kTargetLoad;
		delta /= kCPUPerformanceScaleMax;

		decrease_cpu_performance(delta);
	} else {
		int32 delta = load - kTargetLoad;
		delta *= kMaxLoad - kTargetLoad;
		delta /= kCPUPerformanceScaleMax;

		increase_cpu_performance(delta);
	}
}


/* static */ int32
CPUEntry::_RescheduleEvent(timer* /* unused */)
{
	get_cpu_struct()->invoke_scheduler = true;
	get_cpu_struct()->preempted = true;
	return B_HANDLED_INTERRUPT;
}


/* static */ int32
CPUEntry::_UpdateLoadEvent(timer* /* unused */)
{
	CoreEntry::GetCore(smp_get_current_cpu())->ChangeLoad(0);
	CPUEntry::GetCPU(smp_get_current_cpu())->fUpdateLoadEvent = false;
	return B_HANDLED_INTERRUPT;
}


CPUPriorityHeap::CPUPriorityHeap(int32 cpuCount)
	:
	Heap<CPUEntry, int32>(cpuCount)
{
}


void
CPUPriorityHeap::Dump()
{
	kprintf("cpu priority load\n");
	CPUEntry* entry = PeekRoot();
	while (entry) {
		int32 cpu = entry->ID();
		int32 key = GetKey(entry);
		kprintf("%3" B_PRId32 " %8" B_PRId32 " %3" B_PRId32 "%%\n", cpu, key,
			entry->GetLoad() / 10);

		RemoveRoot();
		sDebugCPUHeap.Insert(entry, key);

		entry = PeekRoot();
	}

	entry = sDebugCPUHeap.PeekRoot();
	while (entry) {
		int32 key = GetKey(entry);
		sDebugCPUHeap.RemoveRoot();
		Insert(entry, key);
		entry = sDebugCPUHeap.PeekRoot();
	}
}


CoreEntry::CoreEntry()
	:
	fCPUCount(0),
	fIdleCPUCount(0),
	fThreadCount(0),
	fActiveTime(0),
	fLoad(0),
	fCurrentLoad(0),
	fLoadMeasurementEpoch(0),
	fHighLoad(false),
	fLastLoadUpdate(0)
{
	B_INITIALIZE_SPINLOCK(&fCPULock);
	B_INITIALIZE_SPINLOCK(&fQueueLock);
	B_INITIALIZE_SEQLOCK(&fActiveTimeLock);
	B_INITIALIZE_RW_SPINLOCK(&fLoadLock);
}


void
CoreEntry::Init(int32 id, PackageEntry* package)
{
	fCoreID = id;
	fPackage = package;
}


void
CoreEntry::PushFront(ThreadData* thread, int32 priority)
{
	SCHEDULER_ENTER_FUNCTION();

	fRunQueue.PushFront(thread, priority);
	add_waiting_thread(fWaitingThreads, thread);
	atomic_add(&fThreadCount, 1);
}


void
CoreEntry::PushBack(ThreadData* thread, int32 priority)
{
	SCHEDULER_ENTER_FUNCTION();

	fRunQueue.PushBack(thread, priority);
	add_waiting_thread(fWaitingThreads, thread);
	atomic_add(&fThreadCount, 1);
}


void
CoreEntry::Remove(ThreadData* thread)
{
	SCHEDULER_ENTER_FUNCTION();

	ASSERT(!thread->IsIdle());

	ASSERT(thread->IsEnqueued());
	thread->SetDequeued();

	fRunQueue.Remove(thread);
	remove_waiting_thread(fWaitingThreads, thread);
	atomic_add(&fThreadCount, -1);
}


void
CoreEntry::AddCPU(CPUEntry* cpu)
{
	ASSERT(fCPUCount >= 0);
	ASSERT(fIdleCPUCount >= 0);

	WriteSpinLocker coreLocker(gCoreHeapsLock);

	fIdleCPUCount++;
	if (fCPUCount++ == 0) {
		// The core has been reenabled. The threads that left it have taken
		// their load with them, and the ones that stayed (pinned to its CPU)
		// still count: start a new measurement with what is left. Threads
		// that went to sleep before have an older epoch and add their load
		// to both values when they wake up.
		{
			WriteSpinLocker loadLocker(fLoadLock);
			ASSERT(fCurrentLoad >= 0);
			fLoad = fCurrentLoad;
			fLoadMeasurementEpoch++;
			fLastLoadUpdate = system_time();
		}
		fHighLoad = false;
		gCoreLoadHeap.Insert(this, 0);

		fPackage->AddIdleCore(this);
	}
	fCPUSet.SetBit(cpu->ID());

	fCPUHeap.Insert(cpu, B_IDLE_PRIORITY);
}


void
CoreEntry::RemoveCPU(CPUEntry* cpu, ThreadProcessing& threadPostProcessing)
{
	ASSERT(fCPUCount > 0);
	ASSERT(fIdleCPUCount > 0);

	WriteSpinLocker coreLocker(gCoreHeapsLock);

	fIdleCPUCount--;
	fCPUSet.ClearBit(cpu->ID());
	if (--fCPUCount == 0) {
		// unassign non-queued threads
		thread_map(CoreEntry::_UnassignThread, this);

		// core has been disabled
		if (fHighLoad) {
			gCoreHighLoadHeap.ModifyKey(this, -1);
			ASSERT(gCoreHighLoadHeap.PeekMinimum() == this);
			gCoreHighLoadHeap.RemoveMinimum();
		} else {
			gCoreLoadHeap.ModifyKey(this, -1);
			ASSERT(gCoreLoadHeap.PeekMinimum() == this);
			gCoreLoadHeap.RemoveMinimum();
		}

		fPackage->RemoveIdleCore(this);

		// get rid of threads
		coreLocker.Unlock();
		while (fRunQueue.PeekMaximum() != NULL) {
			ThreadData* threadData = fRunQueue.PeekMaximum();

			Remove(threadData);
			threadData->UnassignCore();

			ASSERT(threadData->Core() == NULL);
			threadPostProcessing(threadData);
		}
		coreLocker.Lock();

		ASSERT(fThreadCount == 0);
	}

	fCPUHeap.ModifyKey(cpu, -1);
	ASSERT(fCPUHeap.PeekRoot() == cpu);
	fCPUHeap.RemoveRoot();

	ASSERT(cpu->GetLoad() >= 0 && cpu->GetLoad() <= kMaxLoad);
	ASSERT(fLoad >= 0);
}


/*!	Takes the threads out of the run queue that none of the core's CPUs may
	run, and hands them to \a threadPostProcessing to be put into the run
	queue of a core that has a CPU of their mask. A thread gets into that
	position when the set of enabled CPUs changes while it is waiting: the
	CPUs of the core leave it alone (see PeekThread()), and nothing else
	looks at it before one of its CPUs here is enabled again.
	The caller must hold the scheduler mode lock for writing.
*/
void
CoreEntry::RemoveStrandedThreads(ThreadProcessing& threadPostProcessing)
{
	if (gSingleCore || fCPUCount == 0)
		return;

	while (true) {
		ThreadData* stranded = NULL;
		ThreadRunQueue::ConstIterator iterator = fRunQueue.GetConstIterator();
		while (iterator.HasNext()) {
			ThreadData* thread = iterator.Next();
			CPUSet mask = thread->GetCPUMask();
			if (!mask.IsEmpty() && !mask.Matches(fCPUSet)) {
				stranded = thread;
				break;
			}
		}
		if (stranded == NULL)
			return;

		Remove(stranded);
		stranded->UnassignCore();

		ASSERT(stranded->Core() == NULL);
		threadPostProcessing(stranded);
	}
}


void
CoreEntry::_UpdateLoad(bool forceUpdate)
{
	SCHEDULER_ENTER_FUNCTION();

	if (fCPUCount <= 0)
		return;

	bigtime_t now = system_time();
	bool intervalEnded = now >= kLoadMeasureInterval + fLastLoadUpdate;
	bool intervalSkipped = now >= kLoadMeasureInterval * 2 + fLastLoadUpdate;

	if (!intervalEnded && !forceUpdate)
		return;

	WriteSpinLocker coreLocker(gCoreHeapsLock);

	// The last CPU of the core may have been disabled while we waited for
	// the lock (a CPU disabled before can still get here, from its load
	// update timer): the core is in no heap then.
	if (fCPUCount <= 0)
		return;

	int32 newKey;
	if (intervalEnded) {
		WriteSpinLocker locker(fLoadLock);

		newKey = intervalSkipped ? fCurrentLoad : GetLoad();

		ASSERT(fCurrentLoad >= 0);
		ASSERT(fLoad >= fCurrentLoad);

		fLoad = fCurrentLoad;
		fLoadMeasurementEpoch++;
		fLastLoadUpdate = now;
	} else
		newKey = GetLoad();

	int32 oldKey = CoreLoadHeap::GetKey(this);

	ASSERT(oldKey >= 0);
	ASSERT(newKey >= 0);

	if (oldKey == newKey)
		return;

	if (newKey > kHighLoad) {
		if (!fHighLoad) {
			gCoreLoadHeap.ModifyKey(this, -1);
			ASSERT(gCoreLoadHeap.PeekMinimum() == this);
			gCoreLoadHeap.RemoveMinimum();

			gCoreHighLoadHeap.Insert(this, newKey);

			fHighLoad = true;
		} else
			gCoreHighLoadHeap.ModifyKey(this, newKey);
	} else if (newKey < kMediumLoad) {
		if (fHighLoad) {
			gCoreHighLoadHeap.ModifyKey(this, -1);
			ASSERT(gCoreHighLoadHeap.PeekMinimum() == this);
			gCoreHighLoadHeap.RemoveMinimum();

			gCoreLoadHeap.Insert(this, newKey);

			fHighLoad = false;
		} else
			gCoreLoadHeap.ModifyKey(this, newKey);
	} else {
		if (fHighLoad)
			gCoreHighLoadHeap.ModifyKey(this, newKey);
		else
			gCoreLoadHeap.ModifyKey(this, newKey);
	}
}


/* static */ void
CoreEntry::_UnassignThread(Thread* thread, void* data)
{
	CoreEntry* core = static_cast<CoreEntry*>(data);
	ThreadData* threadData = thread->scheduler_data;
	if (threadData == NULL) {
		// the thread is still being created: it has no core yet
		return;
	}

	if (!threadData->IsEnqueued() && threadData->Core() == core && thread->pinned_to_cpu == 0)
		threadData->UnassignCore();
}


CoreLoadHeap::CoreLoadHeap(int32 coreCount)
	:
	MinMaxHeap<CoreEntry, int32>(coreCount)
{
}


void
CoreLoadHeap::Dump()
{
	CoreEntry* entry = PeekMinimum();
	while (entry) {
		int32 key = GetKey(entry);

		DebugDumper::DumpCoreLoadHeapEntry(entry);

		RemoveMinimum();
		sDebugCoreHeap.Insert(entry, key);

		entry = PeekMinimum();
	}

	entry = sDebugCoreHeap.PeekMinimum();
	while (entry) {
		int32 key = GetKey(entry);
		sDebugCoreHeap.RemoveMinimum();
		Insert(entry, key);
		entry = sDebugCoreHeap.PeekMinimum();
	}
}


PackageEntry::PackageEntry()
	:
	fIdleCoreCount(0),
	fCoreCount(0)
{
	B_INITIALIZE_RW_SPINLOCK(&fCoreLock);
}


void
PackageEntry::Init(int32 id)
{
	fPackageID = id;
}


void
PackageEntry::AddIdleCore(CoreEntry* core)
{
	fCoreCount++;
	fIdleCoreCount++;
	fIdleCores.Add(core);

	if (fCoreCount == 1)
		gIdlePackageList.Add(this);
}


void
PackageEntry::RemoveIdleCore(CoreEntry* core)
{
	fIdleCores.Remove(core);
	fIdleCoreCount--;
	fCoreCount--;

	if (fCoreCount == 0)
		gIdlePackageList.Remove(this);
}


/* static */ void
DebugDumper::DumpCPURunQueue(CPUEntry* cpu)
{
	ThreadRunQueue::ConstIterator iterator = cpu->fRunQueue.GetConstIterator();

	if (iterator.HasNext()
		&& !thread_is_idle_thread(iterator.Next()->GetThread())) {
		kprintf("\nCPU %" B_PRId32 " run queue:\n", cpu->ID());
		cpu->fRunQueue.Dump();
	}
}


/* static */ void
DebugDumper::DumpCoreRunQueue(CoreEntry* core)
{
	core->fRunQueue.Dump();
}


/* static */ void
DebugDumper::DumpCoreLoadHeapEntry(CoreEntry* entry)
{
	CoreThreadsData threadsData;
	threadsData.fCore = entry;
	threadsData.fLoad = 0;
	thread_map(DebugDumper::_AnalyzeCoreThreads, &threadsData);

	kprintf("%4" B_PRId32 " %11" B_PRId32 "%% %11" B_PRId32 "%% %11" B_PRId32
		"%% %7" B_PRId32 " %5" B_PRIu32 "\n", entry->ID(), entry->fLoad / 10,
		entry->fCurrentLoad / 10, threadsData.fLoad, entry->ThreadCount(),
		entry->fLoadMeasurementEpoch);
}


/* static */ void
DebugDumper::DumpIdleCoresInPackage(PackageEntry* package)
{
	kprintf("%-7" B_PRId32 " ", package->fPackageID);

	DoublyLinkedList<CoreEntry>::ReverseIterator iterator
		= package->fIdleCores.GetReverseIterator();
	if (iterator.HasNext()) {
		while (iterator.HasNext()) {
			CoreEntry* coreEntry = iterator.Next();
			kprintf("%" B_PRId32 "%s", coreEntry->ID(),
				iterator.HasNext() ? ", " : "");
		}
	} else
		kprintf("-");
	kprintf("\n");
}


/* static */ void
DebugDumper::_AnalyzeCoreThreads(Thread* thread, void* data)
{
	CoreThreadsData* threadsData = static_cast<CoreThreadsData*>(data);
	if (thread->scheduler_data->Core() == threadsData->fCore)
		threadsData->fLoad += thread->scheduler_data->GetLoad();
}


static int
dump_run_queue(int /* argc */, char** /* argv */)
{
	int32 cpuCount = smp_get_num_cpus();
	int32 coreCount = gCoreCount;

	for (int32 i = 0; i < coreCount; i++) {
		kprintf("%sCore %" B_PRId32 " run queue:\n", i > 0 ? "\n" : "", i);
		DebugDumper::DumpCoreRunQueue(&gCoreEntries[i]);
	}

	for (int32 i = 0; i < cpuCount; i++)
		DebugDumper::DumpCPURunQueue(&gCPUEntries[i]);

	return 0;
}


static int
dump_cpu_heap(int /* argc */, char** /* argv */)
{
	kprintf("core average_load current_load threads_load threads epoch\n");
	gCoreLoadHeap.Dump();
	kprintf("\n");
	gCoreHighLoadHeap.Dump();

	for (int32 i = 0; i < gCoreCount; i++) {
		if (gCoreEntries[i].CPUCount() < 2)
			continue;

		kprintf("\nCore %" B_PRId32 " heap:\n", i);
		gCoreEntries[i].CPUHeap()->Dump();
	}

	return 0;
}


static int
dump_idle_cores(int /* argc */, char** /* argv */)
{
	kprintf("Idle packages:\n");
	IdlePackageList::ReverseIterator idleIterator
		= gIdlePackageList.GetReverseIterator();

	if (idleIterator.HasNext()) {
		kprintf("package cores\n");

		while (idleIterator.HasNext())
			DebugDumper::DumpIdleCoresInPackage(idleIterator.Next());
	} else
		kprintf("No idle packages.\n");

	return 0;
}


void Scheduler::init_debug_commands()
{
	new(&sDebugCPUHeap) CPUPriorityHeap(smp_get_num_cpus());
	new(&sDebugCoreHeap) CoreLoadHeap(smp_get_num_cpus());

	add_debugger_command_etc("run_queue", &dump_run_queue,
		"List threads in run queue", "\nLists threads in run queue", 0);
	if (!gSingleCore) {
		add_debugger_command_etc("cpu_heap", &dump_cpu_heap,
			"List CPUs in CPU priority heap",
			"\nList CPUs in CPU priority heap", 0);
		add_debugger_command_etc("idle_cores", &dump_idle_cores,
			"List idle cores", "\nList idle cores", 0);
	}
}


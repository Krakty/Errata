/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	POSIX asynchronous I/O (aio_*() and lio_listio()).

	The operations are carried out in user space by a pool of worker threads
	that block in pread(), pwrite(), fsync() or fdatasync(). Workers are
	started on demand, up to kMaxWorkers, and exit after kWorkerIdleTimeout
	without work. The general structure follows FreeBSD's aio: one list of
	outstanding requests in submission order, per-request completion status
	kept in the aiocb, and notification through the request's sigevent.

	The global lock is held only briefly. A submitter hands a request straight
	to an idle worker, which sleeps on its own semaphore; a worker that
	finishes a request takes the next one itself before going idle. Waiters in
	aio_suspend() are woken only by the completion of an operation they wait
	for, and sleep on a semaphore cached per thread.

	Ordering:
	- aio_fsync() completes only after every operation on the same file
	  descriptor that was queued before it has completed.
	- Writes to a descriptor opened with O_APPEND, and operations on
	  descriptors that cannot seek (pipes, sockets, terminals), are carried
	  out one at a time in submission order.
	- Other operations on the same descriptor may run concurrently, like on
	  other systems.

	The status of an aiocb lives in its private members: __state tells
	whether the implementation knows the aiocb at all (and whether its result
	has been retrieved), __error_code is EINPROGRESS until the operation
	finishes, __return_value holds the result. __error_code is published with
	release semantics after __return_value, so aio_error() and aio_return()
	need no lock and are async-signal-safe, as POSIX requires.

	The global lock is only taken with signals deferred, so a signal handler
	may call aio_suspend() or submit requests.
*/


#include <aio.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <errno_private.h>
#include <libroot_private.h>
#include <signal_defs.h>
#include <syscall_utils.h>
#include <syscalls.h>
#include <user_thread.h>


#if __GNUC__ < 4
// gcc 2 (the primary compiler of x86_gcc2) has neither the __atomic
// builtins nor __thread. The atomic functions of <OS.h> are full barriers,
// which is more than every use here needs.
#	define __ATOMIC_RELAXED	0
#	define __ATOMIC_ACQUIRE	0
#	define __ATOMIC_RELEASE	0
#	define __atomic_load_n(pointer, order) atomic_get((int32*)(pointer))
#	define __atomic_store_n(pointer, value, order) \
		atomic_set((int32*)(pointer), (value))
#	define __atomic_exchange_n(pointer, value, order) \
		atomic_get_and_set((int32*)(pointer), (value))
#endif


// aiocb::__state
#define AIO_STATE_QUEUED	0x41494f71	// 'AIOq': operation outstanding
#define AIO_STATE_DONE		0x41494f64	// 'AIOd': finished, result unclaimed
#define AIO_STATE_RETURNED	0x41494f72	// 'AIOr': aio_return() was called

// internal operation codes
enum {
	AIO_OP_READ = 1,
	AIO_OP_WRITE,
	AIO_OP_FSYNC,
	AIO_OP_FDATASYNC
};


static const int32 kMaxWorkers = 64;
static const bigtime_t kWorkerIdleTimeout = 5000000;
static const int32 kLockSpinCount = 200;
static const int32 kLockYieldCount = 100;
static const int32 kMaxFreeRequests = 256;


struct aio_list_group;

struct aio_request {
	aio_request*		next;
	aio_request*		previous;
	struct aiocb*		cb;
	aio_list_group*		group;
	int					fd;
	int					operation;
	bool				serialize;
		// must not start while an earlier request on fd is outstanding
	bool				running;
	struct sigevent		event;
		// notification, copied from the aiocb on completion
};

struct aio_list_group {
	int32				references;
		// one per outstanding request, one for a waiting lio_listio()
	int32				outstanding;
	bool				failed;
	sem_id				waiter;
		// released when outstanding drops to 0 (LIO_WAIT only)
	struct sigevent		event;
		// notification when outstanding drops to 0 (LIO_NOWAIT only)
};

struct aio_waiter {
	aio_waiter*			next;
	sem_id				sem;
	const struct aiocb* const* list;
	int					count;
	bool				woken;
		// a wake-up is pending: further completions need not wake it again
};

struct aio_worker {
	aio_worker*			next;
		// in the idle stack
	sem_id				sem;
	aio_request*		request;
		// handed over by dispatch_request()
};

// a notification to deliver after the lock has been released
struct aio_notification {
	aio_notification*	next;
	struct sigevent		event;
};

// what to wake and notify once the lock has been released
struct aio_wakeups {
	aio_request*		completed;
		// to notify and free
	aio_notification*	notifications;
	sem_id				sems[8];
	int32				count;
};


static int32 sLockWord;
static aio_request* sFreeRequests;
static int32 sFreeRequestCount;
static aio_request* sFirstRequest;
static aio_request* sLastRequest;
static int32 sOutstanding;
static int32 sQueuedNotRunning;
static int32 sWorkers;
static aio_worker* sIdleWorkers;
static aio_waiter* sWaiters;

static pthread_once_t sSuspendKeyOnce = PTHREAD_ONCE_INIT;
static pthread_key_t sSuspendKey;
static bool sSuspendKeyCreated;
#if __GNUC__ >= 4
static __thread sem_id sSuspendSem = -1;
	// the value of sSuspendKey, for quicker access
#endif


// #pragma mark - locking


static inline void
cpu_relax()
{
#if defined(__i386__) || defined(__x86_64__)
	__asm__ __volatile__("pause");
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ __volatile__("yield");
#endif
}


/*!	The lock is held only for a few list operations, never across a system
	call or an allocation. A spin lock that yields the CPU after a while
	serves that better than a user mutex, which falls into the kernel and
	forms convoys as soon as it is contended.
*/
static inline void
aio_lock()
{
	defer_signals();

	int32 spins = 0;
	while (true) {
		if (__atomic_load_n(&sLockWord, __ATOMIC_RELAXED) == 0
			&& __atomic_exchange_n(&sLockWord, 1, __ATOMIC_ACQUIRE) == 0) {
			return;
		}

		if (++spins < kLockSpinCount)
			cpu_relax();
		else if (spins < kLockSpinCount + kLockYieldCount)
			sched_yield();
		else
			snooze(50);
	}
}


static inline void
aio_unlock()
{
	__atomic_store_n(&sLockWord, 0, __ATOMIC_RELEASE);
	undefer_signals();
}


// #pragma mark - status


static inline void
set_status(struct aiocb* cb, ssize_t returnValue, int error)
{
	cb->__return_value = returnValue;
	__atomic_store_n(&cb->__state, AIO_STATE_DONE, __ATOMIC_RELAXED);
	__atomic_store_n(&cb->__error_code, error, __ATOMIC_RELEASE);
}


static inline bool
is_known(const struct aiocb* cb)
{
	int state = __atomic_load_n(&cb->__state, __ATOMIC_ACQUIRE);
	return state == AIO_STATE_QUEUED || state == AIO_STATE_DONE
		|| state == AIO_STATE_RETURNED;
}


static inline bool
in_progress(const struct aiocb* cb)
{
	return __atomic_load_n(&cb->__state, __ATOMIC_ACQUIRE) == AIO_STATE_QUEUED
		&& __atomic_load_n(&cb->__error_code, __ATOMIC_ACQUIRE) == EINPROGRESS;
}


// #pragma mark - notification


static status_t
validate_event(const struct sigevent* event)
{
	if (event == NULL)
		return B_OK;

	switch (event->sigev_notify) {
		case SIGEV_NONE:
			return B_OK;
		case SIGEV_SIGNAL:
			if (event->sigev_signo <= 0
				|| event->sigev_signo > MAX_SIGNAL_NUMBER) {
				return EINVAL;
			}
			return B_OK;
		case SIGEV_THREAD:
			if (event->sigev_notify_function == NULL)
				return EINVAL;
			return B_OK;
		default:
			return EINVAL;
	}
}


struct thread_notification {
	void	(*function)(union sigval);
	union sigval value;
};


static void*
notification_thread_entry(void* data)
{
	thread_notification notification = *(thread_notification*)data;
	free(data);

	notification.function(notification.value);
	return NULL;
}


static void
deliver_notification(const struct sigevent& event)
{
	switch (event.sigev_notify) {
		case SIGEV_SIGNAL:
		{
			union sigval value = event.sigev_value;
			status_t error = _kern_send_signal(getpid(), event.sigev_signo,
				&value, SIGNAL_FLAG_QUEUING_REQUIRED | SIGNAL_FLAG_ASYNC_IO);
			if (error == EAGAIN) {
				// the signal queue is full: still deliver the signal
				_kern_send_signal(getpid(), event.sigev_signo, &value,
					SIGNAL_FLAG_ASYNC_IO);
			}
			break;
		}

		case SIGEV_THREAD:
		{
			thread_notification* notification = (thread_notification*)
				malloc(sizeof(thread_notification));
			if (notification == NULL)
				break;
			notification->function = event.sigev_notify_function;
			notification->value = event.sigev_value;

			pthread_t thread;
			if (pthread_create(&thread, event.sigev_notify_attributes,
					&notification_thread_entry, notification) != 0) {
				free(notification);
				break;
			}
			pthread_detach(thread);
			break;
		}

		default:
			break;
	}
}


static void
deliver_notifications(aio_notification* notification)
{
	while (notification != NULL) {
		aio_notification* next = notification->next;
		deliver_notification(notification->event);
		free(notification);
		notification = next;
	}
}


/*!	Queues \a event for delivery once the lock has been released. Must be
	called with the lock held.
*/
static void
add_notification(aio_notification** _list, const struct sigevent& event)
{
	if (event.sigev_notify != SIGEV_SIGNAL
		&& event.sigev_notify != SIGEV_THREAD) {
		return;
	}

	aio_notification* notification
		= (aio_notification*)malloc(sizeof(aio_notification));
	if (notification == NULL)
		return;

	notification->event = event;
	notification->next = *_list;
	*_list = notification;
}


static void
add_wakeup(aio_wakeups* wakeups, sem_id sem)
{
	if (wakeups->count < (int32)(sizeof(wakeups->sems) / sizeof(sem_id)))
		wakeups->sems[wakeups->count++] = sem;
	else
		release_sem_etc(sem, 1, B_DO_NOT_RESCHEDULE);
}


static void
init_wakeups(aio_wakeups* wakeups)
{
	wakeups->completed = NULL;
	wakeups->notifications = NULL;
	wakeups->count = 0;
}


/*!	Wakes the threads and delivers the notifications collected in
	\a wakeups. Must be called without the lock held: a woken thread may run
	on this CPU right away.
*/
static void
deliver_wakeups(aio_wakeups* wakeups)
{
	for (int32 i = 0; i < wakeups->count; i++)
		release_sem(wakeups->sems[i]);

	aio_request* request = wakeups->completed;
	while (request != NULL) {
		aio_request* next = request->next;
		deliver_notification(request->event);
		free(request);
		request = next;
	}

	deliver_notifications(wakeups->notifications);
}


/*!	Wakes those waiting in aio_suspend() for \a cb. Must be called with the
	lock held.
*/
static void
wake_waiters(const struct aiocb* cb, aio_wakeups* wakeups)
{
	for (aio_waiter* waiter = sWaiters; waiter != NULL; waiter = waiter->next) {
		if (waiter->woken)
			continue;
		for (int i = 0; i < waiter->count; i++) {
			if (waiter->list[i] == cb) {
				waiter->woken = true;
				add_wakeup(wakeups, waiter->sem);
				break;
			}
		}
	}
}


static void
put_group(aio_list_group* group)
{
	if (--group->references == 0) {
		if (group->waiter >= 0)
			delete_sem(group->waiter);
		free(group);
	}
}


// #pragma mark - request list


static void
remove_request(aio_request* request)
{
	if (request->previous != NULL)
		request->previous->next = request->next;
	else
		sFirstRequest = request->next;

	if (request->next != NULL)
		request->next->previous = request->previous;
	else
		sLastRequest = request->previous;

	sOutstanding--;
}


/*!	Puts \a request on the free list, or frees it once the lock has been
	released. Must be called with the lock held.
*/
static void
release_request(aio_request* request, aio_wakeups* wakeups = NULL)
{
	if (sFreeRequestCount < kMaxFreeRequests || wakeups == NULL) {
		request->next = sFreeRequests;
		sFreeRequests = request;
		sFreeRequestCount++;
		return;
	}

	request->event.sigev_notify = SIGEV_NONE;
	request->next = wakeups->completed;
	wakeups->completed = request;
}


/*!	Finishes \a request: publishes its result, removes it from the list and
	collects the notifications that are due. Must be called with the lock
	held.
*/
static void
complete_request(aio_request* request, ssize_t returnValue, int error,
	aio_wakeups* wakeups)
{
	remove_request(request);

	struct aiocb* cb = request->cb;
	request->event = cb->aio_sigevent;
		// read before the status is published: the aiocb may be reused
		// right afterwards
	set_status(cb, returnValue, error);

	aio_list_group* group = request->group;
	if (group != NULL) {
		if (error != 0)
			group->failed = true;
		if (--group->outstanding == 0) {
			if (group->waiter >= 0) {
				// only while lio_listio() still waits; it holds a reference
				if (group->references > 1)
					add_wakeup(wakeups, group->waiter);
			}
			else
				add_notification(&wakeups->notifications, group->event);
		}
		put_group(group);
	}

	if (request->event.sigev_notify == SIGEV_SIGNAL
		|| request->event.sigev_notify == SIGEV_THREAD) {
		// notified and freed once the lock has been released
		request->next = wakeups->completed;
		wakeups->completed = request;
	} else
		release_request(request, wakeups);

	if (sWaiters != NULL)
		wake_waiters(cb, wakeups);
}


/*!	Returns whether \a request may start now. Must be called with the lock
	held.
*/
static bool
is_startable(aio_request* request)
{
	if (!request->serialize && request->operation != AIO_OP_FSYNC
		&& request->operation != AIO_OP_FDATASYNC) {
		return true;
	}

	// An fsync covers everything queued before it on the descriptor, and
	// serialized requests keep their submission order.
	for (aio_request* other = request->previous; other != NULL;
			other = other->previous) {
		if (other->fd == request->fd)
			return false;
	}
	return true;
}


// #pragma mark - workers


static ssize_t
perform_request(aio_request* request, int* _error)
{
	struct aiocb* cb = request->cb;
	void* buffer = (void*)cb->aio_buf;
	ssize_t result;

	switch (request->operation) {
		case AIO_OP_READ:
			do {
				result = pread(cb->aio_fildes, buffer, cb->aio_nbytes,
					cb->aio_offset);
				if (result < 0 && errno == ESPIPE)
					result = read(cb->aio_fildes, buffer, cb->aio_nbytes);
			} while (result < 0 && errno == EINTR);
			break;

		case AIO_OP_WRITE:
			do {
				if (request->serialize) {
					// O_APPEND or not seekable: the offset does not apply
					result = write(cb->aio_fildes, buffer, cb->aio_nbytes);
				} else {
					result = pwrite(cb->aio_fildes, buffer, cb->aio_nbytes,
						cb->aio_offset);
					if (result < 0 && errno == ESPIPE) {
						result = write(cb->aio_fildes, buffer,
							cb->aio_nbytes);
					}
				}
			} while (result < 0 && errno == EINTR);
			break;

		case AIO_OP_FSYNC:
			result = fsync(cb->aio_fildes);
			break;

		case AIO_OP_FDATASYNC:
			result = fdatasync(cb->aio_fildes);
			break;

		default:
			result = -1;
			errno = EINVAL;
			break;
	}

	*_error = result < 0 ? errno : 0;
	return result < 0 ? -1 : result;
}


struct aio_handoff {
	aio_worker*		worker;
		// an idle worker, or NULL if a new one is to be started
	aio_request*	request;
};


static void* worker_thread_entry(void* data);


/*!	Gives \a request, which must be startable and marked running, to an idle
	worker, or starts a new worker for it. Returns false if there is no worker
	for it now; then a busy worker will take it once it is done. Must be called
	with the lock held; the worker must be woken with wake_worker() after the
	lock has been released.
*/
static bool
hand_off(aio_request* request, aio_handoff* _handoff)
{
	_handoff->request = request;

	aio_worker* worker = sIdleWorkers;
	if (worker != NULL) {
		sIdleWorkers = worker->next;
		worker->next = NULL;
		worker->request = request;
		_handoff->worker = worker;
		return true;
	}

	if (sWorkers >= kMaxWorkers)
		return false;

	sWorkers++;
	_handoff->worker = NULL;
	return true;
}


static void
start_worker_failed(aio_request* request)
{
	aio_wakeups wakeups;
	init_wakeups(&wakeups);

	aio_lock();
	sWorkers--;
	if (sWorkers > 0) {
		// put the request back: a running worker will take it
		request->running = false;
		sQueuedNotRunning++;
	} else
		complete_request(request, -1, EAGAIN, &wakeups);
	aio_unlock();

	deliver_wakeups(&wakeups);
}


static void
wake_worker(const aio_handoff& handoff)
{
	if (handoff.worker != NULL) {
		release_sem(handoff.worker->sem);
		return;
	}

	aio_worker* worker = (aio_worker*)malloc(sizeof(aio_worker));
	if (worker == NULL) {
		start_worker_failed(handoff.request);
		return;
	}
	worker->sem = create_sem(0, "aio worker");
	if (worker->sem < 0) {
		free(worker);
		start_worker_failed(handoff.request);
		return;
	}
	worker->next = NULL;
	worker->request = handoff.request;

	// The worker starts with all signals blocked: notification signals are
	// sent to the team and must reach one of the application's threads.
	sigset_t allSignals;
	sigset_t previousMask;
	sigfillset(&allSignals);
	pthread_sigmask(SIG_BLOCK, &allSignals, &previousMask);

	pthread_attr_t attributes;
	pthread_attr_init(&attributes);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);

	pthread_t thread;
	int error = pthread_create(&thread, &attributes, &worker_thread_entry,
		worker);

	pthread_attr_destroy(&attributes);
	pthread_sigmask(SIG_SETMASK, &previousMask, NULL);

	if (error != 0) {
		delete_sem(worker->sem);
		free(worker);
		start_worker_failed(handoff.request);
	}
}


/*!	Takes the next startable request for the calling worker and hands further
	startable requests to idle workers. Must be called with the lock held.
	Returns the number of entries filled in \a handoffs.
*/
static int
take_work(aio_request** _request, aio_handoff* handoffs, int maxHandoffs)
{
	*_request = NULL;
	int count = 0;

	if (sQueuedNotRunning == 0)
		return 0;

	for (aio_request* request = sFirstRequest; request != NULL;
			request = request->next) {
		if (request->running || !is_startable(request))
			continue;

		if (*_request == NULL) {
			request->running = true;
			sQueuedNotRunning--;
			*_request = request;
		} else {
			if (count >= maxHandoffs || sIdleWorkers == NULL)
				break;
			request->running = true;
			sQueuedNotRunning--;
			hand_off(request, &handoffs[count++]);
		}

		if (sQueuedNotRunning == 0)
			break;
	}

	return count;
}


static void*
worker_thread_entry(void* data)
{
	aio_worker* worker = (aio_worker*)data;
	aio_request* request = worker->request;
	worker->request = NULL;

	while (true) {
		if (request == NULL) {
			// idle: wait for a request
			status_t status = acquire_sem_etc(worker->sem, 1,
				B_RELATIVE_TIMEOUT, kWorkerIdleTimeout);

			aio_lock();
			request = worker->request;
			worker->request = NULL;
			if (request == NULL && status == B_TIMED_OUT) {
				// still in the idle stack: leave it and exit
				aio_worker** link = &sIdleWorkers;
				while (*link != NULL && *link != worker)
					link = &(*link)->next;
				if (*link == worker) {
					*link = worker->next;
					sWorkers--;
					aio_unlock();
					break;
				}
			}
			aio_unlock();

			if (request == NULL)
				continue;
		}

		int error;
		ssize_t result = perform_request(request, &error);

		aio_wakeups wakeups;
		init_wakeups(&wakeups);
		aio_handoff handoffs[4];

		aio_lock();
		complete_request(request, result, error, &wakeups);
		int handoffCount = take_work(&request, handoffs, 4);
		if (request == NULL) {
			worker->next = sIdleWorkers;
			sIdleWorkers = worker;
		}
		aio_unlock();

		for (int i = 0; i < handoffCount; i++)
			wake_worker(handoffs[i]);
		deliver_wakeups(&wakeups);
	}

	delete_sem(worker->sem);
	free(worker);
	return NULL;
}


// #pragma mark - submission


/*!	Checks \a cb for an operation and creates the request for it. Returns an
	error code without changing \a cb if the request cannot be accepted.
*/
static status_t
prepare_request(struct aiocb* cb, int operation, aio_request* request)
{
	if (cb == NULL)
		return EINVAL;

	// A descriptor that is not valid, or not open for the operation, is
	// reported through the aiocb by the read or write itself, as on other
	// systems; aio_fsync() reports it right away, as POSIX requires.
	int flags = fcntl(cb->aio_fildes, F_GETFL);
	if (operation == AIO_OP_FSYNC || operation == AIO_OP_FDATASYNC) {
		if (flags < 0)
			return EBADF;
		int accessMode = flags & O_ACCMODE;
		if (accessMode != O_WRONLY && accessMode != O_RDWR)
			return EBADF;
	}

	if (operation == AIO_OP_READ || operation == AIO_OP_WRITE) {
		if (cb->aio_reqprio < 0 || cb->aio_reqprio > AIO_PRIO_DELTA_MAX)
			return EINVAL;
		if (cb->aio_nbytes > SSIZE_MAX)
			return EINVAL;
	}

	status_t error = validate_event(&cb->aio_sigevent);
	if (error != B_OK)
		return error;

	bool serialize = false;
	if ((operation == AIO_OP_READ || operation == AIO_OP_WRITE) && flags >= 0) {
		bool seekable = lseek(cb->aio_fildes, 0, SEEK_CUR) >= 0;
		if (seekable && cb->aio_offset < 0)
			return EINVAL;
		serialize = !seekable
			|| (operation == AIO_OP_WRITE && (flags & O_APPEND) != 0);
	}

	request->next = NULL;
	request->previous = NULL;
	request->cb = cb;
	request->group = NULL;
	request->fd = cb->aio_fildes;
	request->operation = operation;
	request->serialize = serialize;
	request->running = false;
	return B_OK;
}


/*!	Returns a copy of \a request from the free list or the heap, or NULL if
	out of memory. Must be called with the lock held; it may be released and
	re-acquired in between.
*/
static aio_request*
allocate_request(const aio_request& request)
{
	aio_request* copy = sFreeRequests;
	if (copy != NULL) {
		sFreeRequests = copy->next;
		sFreeRequestCount--;
	} else {
		aio_unlock();
		copy = (aio_request*)malloc(sizeof(aio_request));
		aio_lock();
		if (copy == NULL)
			return NULL;
	}

	*copy = request;
	return copy;
}


/*!	Appends \a request to the list. Must be called with the lock held. */
static void
enqueue_request(aio_request* request)
{
	struct aiocb* cb = request->cb;
	cb->__return_value = -1;
	__atomic_store_n(&cb->__error_code, EINPROGRESS, __ATOMIC_RELAXED);
	__atomic_store_n(&cb->__state, AIO_STATE_QUEUED, __ATOMIC_RELEASE);

	request->previous = sLastRequest;
	if (sLastRequest != NULL)
		sLastRequest->next = request;
	else
		sFirstRequest = request;
	sLastRequest = request;

	sOutstanding++;
	sQueuedNotRunning++;
}


/*!	Queues \a request and starts it if possible. Must be called with the lock
	held; returns whether \a _handoff must be passed to wake_worker() after
	the lock has been released.
*/
static bool
dispatch_request(aio_request* request, aio_handoff* _handoff)
{
	enqueue_request(request);

	if (!is_startable(request))
		return false;

	request->running = true;
	sQueuedNotRunning--;
	if (hand_off(request, _handoff))
		return true;

	// all workers are busy: the first to finish will take it
	request->running = false;
	sQueuedNotRunning++;
	return false;
}


static int
submit(struct aiocb* cb, int operation)
{
	aio_request template_;
	status_t error = prepare_request(cb, operation, &template_);
	if (error != B_OK)
		RETURN_AND_SET_ERRNO(error);

	aio_lock();

	aio_request* request = allocate_request(template_);
	if (request == NULL) {
		aio_unlock();
		RETURN_AND_SET_ERRNO(EAGAIN);
	}

	if (sOutstanding >= AIO_MAX) {
		release_request(request);
		aio_unlock();
		RETURN_AND_SET_ERRNO(EAGAIN);
	}

	aio_handoff handoff;
	bool wake = dispatch_request(request, &handoff);

	aio_unlock();

	if (wake)
		wake_worker(handoff);
	return 0;
}


// #pragma mark - public API


int
aio_read(struct aiocb* cb)
{
	return submit(cb, AIO_OP_READ);
}


int
aio_write(struct aiocb* cb)
{
	return submit(cb, AIO_OP_WRITE);
}


int
aio_fsync(int operation, struct aiocb* cb)
{
	if (operation == O_SYNC)
		return submit(cb, AIO_OP_FSYNC);
	if (operation == O_DSYNC)
		return submit(cb, AIO_OP_FDATASYNC);

	RETURN_AND_SET_ERRNO(EINVAL);
}


int
aio_error(const struct aiocb* cb)
{
	if (cb == NULL || !is_known(cb))
		return EINVAL;

	return __atomic_load_n(&cb->__error_code, __ATOMIC_ACQUIRE);
}


ssize_t
aio_return(struct aiocb* cb)
{
	if (cb == NULL)
		RETURN_AND_SET_ERRNO(EINVAL);

	int state = __atomic_load_n(&cb->__state, __ATOMIC_ACQUIRE);
	if (state != AIO_STATE_DONE
		|| __atomic_load_n(&cb->__error_code, __ATOMIC_ACQUIRE)
			== EINPROGRESS) {
		// not submitted, still in progress, or already retrieved
		RETURN_AND_SET_ERRNO(EINVAL);
	}

	ssize_t result = cb->__return_value;
	__atomic_store_n(&cb->__state, AIO_STATE_RETURNED, __ATOMIC_RELEASE);
	return result;
}


int
aio_cancel(int fd, struct aiocb* cb)
{
	if (fcntl(fd, F_GETFD) < 0)
		RETURN_AND_SET_ERRNO(EBADF);

	if (cb != NULL && cb->aio_fildes != fd)
		RETURN_AND_SET_ERRNO(EINVAL);

	bool canceled = false;
	bool notCanceled = false;
	aio_wakeups wakeups;
	init_wakeups(&wakeups);

	aio_lock();

	aio_request* request = sFirstRequest;
	while (request != NULL) {
		aio_request* next = request->next;
		if (request->fd == fd && (cb == NULL || request->cb == cb)) {
			if (request->running) {
				notCanceled = true;
			} else {
				sQueuedNotRunning--;
				complete_request(request, -1, ECANCELED, &wakeups);
				canceled = true;
			}
		}
		request = next;
	}

	aio_unlock();

	deliver_wakeups(&wakeups);

	if (notCanceled)
		return AIO_NOTCANCELED;
	if (canceled)
		return AIO_CANCELED;
	return AIO_ALLDONE;
}


static void
delete_suspend_sem(void* data)
{
	delete_sem((sem_id)(addr_t)data);
}


static void
init_suspend_key()
{
	if (pthread_key_create(&sSuspendKey, &delete_suspend_sem) == 0)
		sSuspendKeyCreated = true;
}


/*!	Returns the calling thread's semaphore for aio_suspend(), with a count
	of 0.
*/
static sem_id
get_suspend_sem()
{
#if __GNUC__ >= 4
	sem_id sem = sSuspendSem;
#else
	pthread_once(&sSuspendKeyOnce, &init_suspend_key);
	sem_id sem = -1;
	if (sSuspendKeyCreated) {
		void* value = pthread_getspecific(sSuspendKey);
		if (value != NULL)
			sem = (sem_id)(addr_t)value;
	}
#endif
	if (sem >= 0) {
		// drop wake-ups that arrived after the last wait had ended
		int32 count;
		if (get_sem_count(sem, &count) == B_OK && count > 0)
			acquire_sem_etc(sem, count, B_RELATIVE_TIMEOUT, 0);
		return sem;
	}

	pthread_once(&sSuspendKeyOnce, &init_suspend_key);
	sem = create_sem(0, "aio suspend");
	if (sem < 0)
		return sem;

#if __GNUC__ >= 4
	sSuspendSem = sem;
#endif
	if (sSuspendKeyCreated)
		pthread_setspecific(sSuspendKey, (void*)(addr_t)sem);
	return sem;
}


static bool
any_done(const struct aiocb* const list[], int count, bool* _anyInProgress)
{
	bool anyInProgress = false;
	for (int i = 0; i < count; i++) {
		const struct aiocb* cb = list[i];
		if (cb == NULL)
			continue;
		if (!in_progress(cb))
			return true;
		anyInProgress = true;
	}

	*_anyInProgress = anyInProgress;
	return false;
}


/*!	Waits until a listed operation is no longer in progress. */
int
aio_suspend(const struct aiocb* const list[], int count,
	const struct timespec* timeout)
{
	if (count < 0 || (count > 0 && list == NULL))
		RETURN_AND_SET_ERRNO(EINVAL);

	bigtime_t deadline = B_INFINITE_TIMEOUT;
	if (timeout != NULL) {
		if (timeout->tv_sec < 0 || timeout->tv_nsec < 0
			|| timeout->tv_nsec >= 1000000000) {
			RETURN_AND_SET_ERRNO(EINVAL);
		}
		bigtime_t relative = (bigtime_t)timeout->tv_sec * 1000000
			+ (timeout->tv_nsec + 999) / 1000;
		deadline = system_time() + relative;
	}

	// The status of an aiocb can be read without the lock.
	bool anyInProgress;
	if (any_done(list, count, &anyInProgress) || !anyInProgress)
		return 0;

	aio_waiter waiter;
	waiter.sem = get_suspend_sem();
	if (waiter.sem < 0)
		RETURN_AND_SET_ERRNO(EAGAIN);
	waiter.list = list;
	waiter.count = count;
	waiter.woken = false;

	status_t status = B_OK;

	aio_lock();
	waiter.next = sWaiters;
	sWaiters = &waiter;

	while (!any_done(list, count, &anyInProgress) && anyInProgress) {
		if (status == B_TIMED_OUT || status == B_INTERRUPTED)
			break;

		aio_unlock();
		status = acquire_sem_etc(waiter.sem, 1,
			B_CAN_INTERRUPT | B_ABSOLUTE_TIMEOUT, deadline);
		aio_lock();
		waiter.woken = false;

		if (status == B_WOULD_BLOCK)
			status = B_TIMED_OUT;
		else if (status == B_OK)
			continue;
	}

	bool done = any_done(list, count, &anyInProgress) || !anyInProgress;

	aio_waiter** link = &sWaiters;
	while (*link != &waiter)
		link = &(*link)->next;
	*link = waiter.next;

	aio_unlock();

	if (done)
		return 0;

	switch (status) {
		case B_TIMED_OUT:
			RETURN_AND_SET_ERRNO(EAGAIN);
		case B_INTERRUPTED:
			RETURN_AND_SET_ERRNO(EINTR);
		default:
			RETURN_AND_SET_ERRNO(status);
	}
}


int
lio_listio(int mode, struct aiocb* const list[], int count,
	struct sigevent* event)
{
	if (mode != LIO_WAIT && mode != LIO_NOWAIT)
		RETURN_AND_SET_ERRNO(EINVAL);
	if (count < 0 || count > AIO_LISTIO_MAX || (count > 0 && list == NULL))
		RETURN_AND_SET_ERRNO(EINVAL);
	if (mode == LIO_NOWAIT && validate_event(event) != B_OK)
		RETURN_AND_SET_ERRNO(EINVAL);

	// count the operations
	int operations = 0;
	for (int i = 0; i < count; i++) {
		struct aiocb* cb = list[i];
		if (cb != NULL && (cb->aio_lio_opcode == LIO_READ
				|| cb->aio_lio_opcode == LIO_WRITE)) {
			operations++;
		}
	}

	aio_list_group* group = (aio_list_group*)malloc(sizeof(aio_list_group));
	if (group == NULL)
		RETURN_AND_SET_ERRNO(EAGAIN);

	group->references = 1;
	group->outstanding = 1;
		// held until all requests are queued
	group->failed = false;
	group->waiter = -1;
	if (mode == LIO_NOWAIT && event != NULL)
		group->event = *event;
	else
		group->event.sigev_notify = SIGEV_NONE;

	if (mode == LIO_WAIT) {
		group->waiter = create_sem(0, "lio_listio");
		if (group->waiter < 0) {
			free(group);
			RETURN_AND_SET_ERRNO(EAGAIN);
		}
	}

	aio_lock();
	bool tooMany = sOutstanding + operations > AIO_MAX;
	aio_unlock();
	if (tooMany) {
		if (group->waiter >= 0)
			delete_sem(group->waiter);
		free(group);
		RETURN_AND_SET_ERRNO(EAGAIN);
	}

	bool submitFailed = false;
	for (int i = 0; i < count; i++) {
		struct aiocb* cb = list[i];
		if (cb == NULL)
			continue;

		int operation;
		if (cb->aio_lio_opcode == LIO_READ)
			operation = AIO_OP_READ;
		else if (cb->aio_lio_opcode == LIO_WRITE)
			operation = AIO_OP_WRITE;
		else if (cb->aio_lio_opcode == LIO_NOP)
			continue;
		else {
			set_status(cb, -1, EINVAL);
			submitFailed = true;
			continue;
		}

		aio_request template_;
		status_t error = prepare_request(cb, operation, &template_);
		if (error != B_OK) {
			// the operation is not queued: report it through the aiocb
			set_status(cb, -1, error);
			submitFailed = true;
			continue;
		}

		aio_lock();
		aio_request* request = allocate_request(template_);
		if (request == NULL) {
			aio_unlock();
			set_status(cb, -1, EAGAIN);
			submitFailed = true;
			continue;
		}
		request->group = group;
		group->references++;
		group->outstanding++;
		aio_handoff handoff;
		bool wake = dispatch_request(request, &handoff);
		aio_unlock();

		if (wake)
			wake_worker(handoff);
	}

	// drop the submission's hold on the group
	aio_wakeups wakeups;
	init_wakeups(&wakeups);
	aio_lock();
	if (submitFailed)
		group->failed = true;
	if (--group->outstanding == 0) {
		if (group->waiter >= 0)
			add_wakeup(&wakeups, group->waiter);
		else
			add_notification(&wakeups.notifications, group->event);
	}
	if (mode == LIO_NOWAIT)
		put_group(group);
	aio_unlock();

	deliver_wakeups(&wakeups);

	if (mode == LIO_NOWAIT) {
		if (submitFailed)
			RETURN_AND_SET_ERRNO(EIO);
		return 0;
	}

	// LIO_WAIT
	status_t status;
	do {
		status = acquire_sem_etc(group->waiter, 1, B_CAN_INTERRUPT, 0);
	} while (status == B_WOULD_BLOCK);

	aio_lock();
	bool failed = group->failed;
	put_group(group);
	aio_unlock();

	if (status == B_INTERRUPTED)
		RETURN_AND_SET_ERRNO(EINTR);
	if (failed)
		RETURN_AND_SET_ERRNO(EIO);
	return 0;
}


// #pragma mark - fork support


void
__aio_before_fork()
{
	aio_lock();
}


void
__aio_after_fork_parent()
{
	aio_unlock();
}


void
__aio_after_fork_child()
{
	// The child has no worker threads, and no asynchronous I/O is inherited.
	// The semaphores of the workers and of the waiters belong to the parent.
	aio_request* request = sFirstRequest;
	while (request != NULL) {
		aio_request* next = request->next;
		free(request);
			// its group is lost as well; the child cannot wait for it
		request = next;
	}

	sFirstRequest = NULL;
	sLastRequest = NULL;
	sOutstanding = 0;
	sQueuedNotRunning = 0;
	sWorkers = 0;
	sIdleWorkers = NULL;
	sWaiters = NULL;

	// only the forking thread lives on in the child
#if __GNUC__ >= 4
	sSuspendSem = -1;
#endif
	if (sSuspendKeyCreated)
		pthread_setspecific(sSuspendKey, NULL);

	sLockWord = 0;
		// The deferral of aio_lock() in __aio_before_fork() is not undone
		// here: the kernel does not copy the parent's count to the forked
		// thread, it starts it with the one deferral that fork() undoes.
		// One more undefer_signals() left every child with a count of -1,
		// and the next defer_signals() deferred nothing.
}

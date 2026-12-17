/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	Contended pthread mutexes, timed locks, condition variables and rwlocks.

	A released mutex is no longer handed to a waiting thread: the waiter is
	woken up and competes for it. This checks that mutual exclusion holds,
	that no waiter is left sleeping (a lost wakeup shows up as a hang), that
	no waiter starves, and that condition variable signals, which still are
	hand-offs, are not lost. It also reports the contended lock rate.
*/


#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


#define THREADS		16
#define LOOPS		200000
#define RW_LOOPS	4000


static pthread_mutex_t sMutex = PTHREAD_MUTEX_INITIALIZER;
static long sCounter;
static volatile int sInside;
static long sPerThread[THREADS];
static int sFailed;


static double
now()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}


static void
fail(const char* message)
{
	fprintf(stderr, "FAIL: %s\n", message);
	sFailed = 1;
}


static void*
mutex_thread(void* data)
{
	long index = (long)data;
	for (long i = 0; i < LOOPS; i++) {
		if (i % 64 == 0) {
			struct timespec timeout;
			clock_gettime(CLOCK_REALTIME, &timeout);
			timeout.tv_sec += 10;
			int status = pthread_mutex_timedlock(&sMutex, &timeout);
			if (status != 0) {
				fail("pthread_mutex_timedlock() did not get the lock");
				return NULL;
			}
		} else if (i % 17 == 0) {
			while (pthread_mutex_trylock(&sMutex) != 0)
				;
		} else
			pthread_mutex_lock(&sMutex);

		if (sInside++ != 0)
			fail("two threads in the critical section");
		sCounter++;
		sPerThread[index]++;
		sInside--;
		pthread_mutex_unlock(&sMutex);
	}
	return NULL;
}


static void
test_mutex(int threads)
{
	pthread_t thread[THREADS];
	sCounter = 0;
	memset(sPerThread, 0, sizeof(sPerThread));

	double start = now();
	for (long i = 0; i < threads; i++)
		pthread_create(&thread[i], NULL, mutex_thread, (void*)i);
	for (int i = 0; i < threads; i++)
		pthread_join(thread[i], NULL);
	double elapsed = now() - start;

	if (sCounter != (long)threads * LOOPS)
		fail("lost increments");
	for (int i = 0; i < threads; i++) {
		if (sPerThread[i] != LOOPS)
			fail("a thread did not finish its loops");
	}
	printf("mutex, %2d threads: %.2f Mlocks/s\n", threads,
		sCounter / elapsed / 1e6);
}


// #pragma mark - condition variable


#define ITEMS		200000
#define QUEUE_SIZE	8

static pthread_mutex_t sQueueLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sNotEmpty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t sNotFull = PTHREAD_COND_INITIALIZER;
static int sQueue[QUEUE_SIZE];
static int sQueueCount;
static int sQueueHead;
static long sProduced;
static long sConsumed;
static long long sConsumedSum;


static void*
producer_thread(void* data)
{
	(void)data;
	while (true) {
		pthread_mutex_lock(&sQueueLock);
		while (sQueueCount == QUEUE_SIZE && sProduced < ITEMS)
			pthread_cond_wait(&sNotFull, &sQueueLock);
		if (sProduced == ITEMS) {
			// wake up the other producers waiting for room
			pthread_cond_broadcast(&sNotFull);
			pthread_mutex_unlock(&sQueueLock);
			return NULL;
		}
		sQueue[(sQueueHead + sQueueCount++) % QUEUE_SIZE] = (int)++sProduced;
		pthread_cond_signal(&sNotEmpty);
		if (sProduced == ITEMS)
			pthread_cond_broadcast(&sNotEmpty);
		pthread_mutex_unlock(&sQueueLock);
	}
}


static void*
consumer_thread(void* data)
{
	(void)data;
	while (true) {
		pthread_mutex_lock(&sQueueLock);
		while (sQueueCount == 0 && sConsumed < ITEMS)
			pthread_cond_wait(&sNotEmpty, &sQueueLock);
		if (sQueueCount == 0) {
			pthread_cond_broadcast(&sNotEmpty);
			pthread_mutex_unlock(&sQueueLock);
			return NULL;
		}
		sConsumedSum += sQueue[sQueueHead];
		sQueueHead = (sQueueHead + 1) % QUEUE_SIZE;
		sQueueCount--;
		sConsumed++;
		pthread_cond_signal(&sNotFull);
		if (sConsumed == ITEMS)
			pthread_cond_broadcast(&sNotEmpty);
		pthread_mutex_unlock(&sQueueLock);
	}
}


static void
test_condition(void)
{
	pthread_t producers[4], consumers[4];
	for (int i = 0; i < 4; i++) {
		pthread_create(&producers[i], NULL, producer_thread, NULL);
		pthread_create(&consumers[i], NULL, consumer_thread, NULL);
	}
	for (int i = 0; i < 4; i++) {
		pthread_join(producers[i], NULL);
		pthread_join(consumers[i], NULL);
	}

	if (sConsumed != ITEMS
		|| sConsumedSum != (long long)ITEMS * (ITEMS + 1) / 2) {
		fail("condition variable queue lost items");
	}
	printf("condition variable queue: ok\n");
}


// #pragma mark - rwlock


static pthread_rwlock_t sRWLock = PTHREAD_RWLOCK_INITIALIZER;
static volatile int sReaders;
static volatile int sWriters;
static long sWrites;


static void*
rwlock_thread(void* data)
{
	long index = (long)data;
	for (long i = 0; i < RW_LOOPS; i++) {
		if ((i + index) % 8 == 0) {
			pthread_rwlock_wrlock(&sRWLock);
			if (sWriters++ != 0 || sReaders != 0)
				fail("writer not exclusive");
			sWrites++;
			sWriters--;
		} else {
			pthread_rwlock_rdlock(&sRWLock);
			__sync_fetch_and_add(&sReaders, 1);
			if (sWriters != 0)
				fail("reader and writer at the same time");
			__sync_fetch_and_sub(&sReaders, 1);
		}
		pthread_rwlock_unlock(&sRWLock);
	}
	return NULL;
}


static void
test_rwlock(void)
{
	pthread_t thread[THREADS];
	for (long i = 0; i < THREADS; i++)
		pthread_create(&thread[i], NULL, rwlock_thread, (void*)i);
	for (int i = 0; i < THREADS; i++)
		pthread_join(thread[i], NULL);

	long expected = 0;
	for (long index = 0; index < THREADS; index++) {
		for (long i = 0; i < RW_LOOPS; i++) {
			if ((i + index) % 8 == 0)
				expected++;
		}
	}
	if (sWrites != expected)
		fail("rwlock lost writes");
	printf("rwlock: ok\n");
}


int
main()
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	// a lost wakeup leaves threads sleeping forever
	alarm(300);

	test_mutex(1);
	test_mutex(2);
	test_mutex(4);
	test_mutex(16);
	test_condition();
	test_rwlock();

	if (sFailed)
		return 1;
	printf("all ok\n");
	return 0;
}

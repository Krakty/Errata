/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef WORK_QUEUE_H
#define WORK_QUEUE_H


#include <new>

#include <OS.h>

#include <locks.h>


/*!	A queue of pieces of work, and the threads that do them: at most a
	given number at a time, and none while there is nothing to do.

	The launch_daemon uses it for what has to wait for somebody else (the
	registrar, which may not run or not answer) on behalf of a message that
	anybody can send as often as they like. The number of threads that wait
	is limited, the work that finds none free waits in the queue: it is
	done later, not dropped.
*/
class WorkQueue {
public:
	class Item {
	public:
								Item()
									:
									fNext(NULL)
								{
								}
		virtual					~Item()
								{
								}

		/*!	Does the work. Called by one of the queue's threads, without
			any lock held.
		*/
		virtual	void			Do() = 0;

		/*!	Whether doing \a other would do the same as this: such an
			item is not added while this one waits.
		*/
		virtual	bool			IsSameAs(const Item* other) const
								{
									return false;
								}

	private:
		friend class WorkQueue;
				Item*			fNext;
	};

								WorkQueue(const char* name, int32 maxThreads,
									int32 maxPending)
									:
									fName(name),
									fFirst(NULL),
									fLast(NULL),
									fPending(0),
									fThreads(0),
									fMaxThreads(maxThreads),
									fMaxPending(maxPending)
								{
									mutex_init(&fLock, "work queue");
								}

	/*!	Adds \a item, which the queue owns from now on, whatever is
		returned.
		\return \c B_OK if the item will be done, or one that is the same
			is waiting to be done. An error code if it will not: there are
			too many waiting, or there is no thread and none could be
			started. The item has been deleted then.
	*/
			status_t			Add(Item* item)
								{
									MutexLocker locker(fLock);

									for (Item* other = fFirst; other != NULL;
											other = other->fNext) {
										if (other->IsSameAs(item)) {
											locker.Unlock();
											delete item;
											return B_OK;
										}
									}

									if (fPending >= fMaxPending) {
										locker.Unlock();
										delete item;
										return B_NO_MEMORY;
									}

									if (fThreads < fMaxThreads) {
										thread_id thread = spawn_thread(
											&_ThreadEntry, fName,
											B_NORMAL_PRIORITY, this);
										if (thread >= 0
											&& resume_thread(thread)
												== B_OK) {
											fThreads++;
										} else {
											if (thread >= 0)
												kill_thread(thread);
											if (fThreads == 0) {
												locker.Unlock();
												delete item;
												return thread < 0 ? thread
													: B_ERROR;
											}
											// those that run get to it
										}
									}

									item->fNext = NULL;
									if (fLast != NULL)
										fLast->fNext = item;
									else
										fFirst = item;
									fLast = item;
									fPending++;
									return B_OK;
								}

	//!	The number of items that wait for a thread.
			int32				CountPending()
								{
									MutexLocker locker(fLock);
									return fPending;
								}

	//!	The number of threads that do or look for work.
			int32				CountThreads()
								{
									MutexLocker locker(fLock);
									return fThreads;
								}

private:
	static	status_t			_ThreadEntry(void* data)
								{
									((WorkQueue*)data)->_Work();
									return B_OK;
								}

			void				_Work()
								{
									while (true) {
										MutexLocker locker(fLock);
										Item* item = fFirst;
										if (item == NULL) {
											// (an item added from now on
											// gets a new thread)
											fThreads--;
											return;
										}

										fFirst = item->fNext;
										if (fFirst == NULL)
											fLast = NULL;
										fPending--;
										locker.Unlock();

										item->Do();
										delete item;
									}
								}

private:
			mutex				fLock;
			const char*			fName;
			Item*				fFirst;
			Item*				fLast;
			int32				fPending;
			int32				fThreads;
			int32				fMaxThreads;
			int32				fMaxPending;
};


#endif	// WORK_QUEUE_H

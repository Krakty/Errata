/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef RESTART_BACKOFF_H
#define RESTART_BACKOFF_H


#include <OS.h>


/*!	Restart policy of a service: a service that exits soon after it was
	launched is relaunched after 1, 2, 4, ... up to 60 seconds, so that one
	that can't run (no display, a missing device) doesn't keep the system
	busy relaunching it. Once it has run for a while, or the user starts it
	explicitly, it is relaunched right away again.
*/
class RestartBackoff {
public:
	static const bigtime_t	kFirstDelay = 1000000;
	static const bigtime_t	kMaxDelay = 60000000;
	static const bigtime_t	kStableRunTime = 30000000;

	enum Change {
		kUnchanged,
		kStarted,
			// the first quick exit: backing off from now on
		kCapped
			// the delay reached its maximum for the first time
	};

							RestartBackoff()
								:
								fDelay(0),
								fGeneration(0),
								fCapped(false)
							{
							}

	/*!	Called when the service exited after running for \a ranFor.
		Returns the delay before it should be relaunched, and in \a _change
		whether that started or capped the backoff.
	*/
			bigtime_t		Exited(bigtime_t ranFor, Change* _change = NULL)
							{
								Change change = kUnchanged;
								if (ranFor >= kStableRunTime) {
									Reset();
								} else if (fDelay == 0) {
									fDelay = kFirstDelay;
									change = kStarted;
								} else {
									fDelay *= 2;
									if (fDelay >= kMaxDelay) {
										fDelay = kMaxDelay;
										if (!fCapped) {
											fCapped = true;
											change = kCapped;
										}
									}
								}
								if (_change != NULL)
									*_change = change;
								return fDelay;
							}

	/*!	Forgets the backoff, and invalidates restarts scheduled under it
		(see Generation()).
	*/
			void			Reset()
							{
								fDelay = 0;
								fCapped = false;
								fGeneration++;
							}

			bigtime_t		Delay() const
								{ return fDelay; }
			bool			IsBackingOff() const
								{ return fDelay > 0; }

	/*!	Changes whenever the backoff is reset: a delayed restart scheduled
		before is stale then.
	*/
			uint32			Generation() const
								{ return fGeneration; }

private:
			bigtime_t		fDelay;
			uint32			fGeneration;
			bool			fCapped;
};


#endif	// RESTART_BACKOFF_H

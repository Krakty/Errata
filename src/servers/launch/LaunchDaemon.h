/*
 * Copyright 2015, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef LAUNCH_DAEMON_H
#define LAUNCH_DAEMON_H


#include <SupportDefs.h>


class BMessage;


// What the launch_daemon tells itself: its threads and its events hand
// these to post_internal_message(), which keeps them in a queue of the
// daemon's own. They are never taken from the looper's queue: whatever
// arrives there with one of these codes was not sent by the daemon.
static const uint32 kMsgEventTriggered = 'ldet';
static const uint32 kMsgRestartJob = 'ldrj';
static const uint32 kMsgUpdateDefaultPort = 'ldup';
static const uint32 kMsgSessionReply = 'ldsr';

// Tells the looper to look into that queue. Says nothing else, and may come
// from anybody.
static const uint32 kMsgInternalWake = 'ldwk';


status_t post_internal_message(const BMessage& message);


#endif // LAUNCH_DAEMON_H

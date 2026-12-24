/*
 * Copyright 2003-2015, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include <syslog.h>

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

#include <launch.h>
#include <syslog_daemon.h>
#include <TLS.h>
#include <TokenSpace.h>
#include <util/KMessage.h>


struct syslog_context {
	char	ident[B_OS_NAME_LENGTH];
	int16	mask;
	int16	facility;
	int32	options;
};

static syslog_context sTeamContext = {
	"",
	-1,
	LOG_USER,
	LOG_CONS
};
static int32 sThreadContextSlot = -1;
static port_id sSystemLoggerPort = -1;
static bool sSystemLoggerLost = false;
	// the syslog daemon we knew has gone
static int32 sSystemLoggerAsked = 0;
	// when the launch_daemon did not tell us the port of its successor (in
	// seconds of system_time(), never 0 then)
static int32 sSystemLoggerRetryTime = 0;
	// for how many seconds it is not asked again after that
	// (Both are read and written by any thread without a lock, as whole
	// 32 bit values: a thread that sees the one of before and the other of
	// after asks once too often, or once too late.)
static int32 sSystemLoggerFull = 0;
	// when a write to the port of a later syslog daemon timed out (in
	// seconds, as above)
static int32 sDroppedMessages = 0;
	// what could not be delivered since the syslog daemon was lost

static const bigtime_t kLoggerLookupTimeout = 1000000;
static const bigtime_t kLoggerWriteTimeout = 1000000;
static const int32 kLoggerFullRetryTime = 5;
static const int32 kLoggerMinRetryTime = 1;
static const int32 kLoggerMaxRetryTime = 32;


static syslog_context *
allocate_context()
{
	syslog_context *context = (syslog_context *)malloc(sizeof(syslog_context));
	if (context == NULL)
		return NULL;

	// inherit the attributes of the team context
	memcpy(context, &sTeamContext, sizeof(syslog_context));
	return context;
}


/*! This function returns the current syslog context structure.
	If there is none for the current thread, it will create one
	that inherits the context attributes from the team and put it
	into TLS.
	If it could not allocate a thread context, it will return the
	team context; this function is guaranteed to return a valid
	syslog context.
*/
static syslog_context *
get_context()
{
	if (sThreadContextSlot == B_NO_MEMORY)
		return &sTeamContext;

	if (sThreadContextSlot < 0) {
		static int32 lock = 0;
		if (atomic_add(&lock, 1) == 0) {
			int32 slot = tls_allocate();

			if (slot < 0) {
				sThreadContextSlot = B_NO_MEMORY;
				return &sTeamContext;
			}

			sThreadContextSlot = slot;
		} else {
			while (sThreadContextSlot == -1)
				snooze(10000);
		}
	}

	syslog_context *context = (syslog_context *)tls_get(sThreadContextSlot);
	if (context == NULL) {
		// try to allocate the context again; it might have
		// been deleted, or there was not enough memory last
		// time
		*tls_address(sThreadContextSlot) = context = allocate_context();
	}
	if (context != NULL)
		return context;

	return &sTeamContext;
}


/*!	Prints simplified syslog message to stderr.
	\a args are left as they are: the caller may use them again.
*/
static void
message_to_console(syslog_context *context, const char *text, va_list args)
{
	if (context->ident[0])
		fprintf(stderr, "'%s' ", context->ident);
	if (context->options & LOG_PID)
		fprintf(stderr, "[%" B_PRId32 "] ", find_thread(NULL));

	// (__va_copy: gcc 2 has no va_copy)
	va_list copy;
	__va_copy(copy, args);
	vfprintf(stderr, text, copy);
	va_end(copy);
	fputc('\n', stderr);
}


/*!	Retrieves the port of the system logger from the launch_daemon.
*/
static port_id
get_system_logger_port()
{
	if (sSystemLoggerPort >= 0)
		return sSystemLoggerPort;

	if (!sSystemLoggerLost) {
		BPrivate::KMessage data;
		if (BPrivate::get_launch_data(B_SYSTEM_LOGGER_SIGNATURE, data)
				== B_OK) {
			sSystemLoggerPort = data.GetInt32("logger_port", -1);
		}
		return sSystemLoggerPort;
	}

	// The syslog daemon we knew is gone, and we are in the middle of
	// whatever the program does, maybe with its locks held: the
	// launch_daemon, which answers when it has launched the daemon again,
	// is not waited for longer than a moment, and after it didn't answer
	// not asked again right away, and later each time it doesn't: a
	// program that logs all the time waits for a second every now and
	// then, however long there is no daemon. The messages are counted
	// meanwhile (and go to the console with LOG_CONS), see
	// send_syslog_message().
	const int32 now = (int32)(system_time() / 1000000) + 1;
	const int32 asked = atomic_get(&sSystemLoggerAsked);
	if (asked != 0 && now - asked < atomic_get(&sSystemLoggerRetryTime))
		return -1;

	BPrivate::KMessage request(BPrivate::B_GET_LAUNCH_DATA);
	BPrivate::KMessage data;
	if (request.AddString("name", B_SYSTEM_LOGGER_SIGNATURE) == B_OK
		&& request.SendTo(BPrivate::get_launch_daemon_port(),
			B_PREFERRED_TOKEN, &data, kLoggerLookupTimeout,
			kLoggerLookupTimeout) == B_OK
		&& (status_t)data.What() == B_OK) {
		sSystemLoggerPort = data.GetInt32("logger_port", -1);
	}

	if (sSystemLoggerPort >= 0) {
		atomic_set(&sSystemLoggerAsked, 0);
		atomic_set(&sSystemLoggerRetryTime, 0);
	} else {
		int32 retryTime = atomic_get(&sSystemLoggerRetryTime);
		if (retryTime < kLoggerMinRetryTime)
			retryTime = kLoggerMinRetryTime;
		else if (retryTime < kLoggerMaxRetryTime)
			retryTime *= 2;
		atomic_set(&sSystemLoggerRetryTime, retryTime);
		atomic_set(&sSystemLoggerAsked,
			(int32)(system_time() / 1000000) + 1);
	}

	return sSystemLoggerPort;
}


/*!	Writes \a message to the port of the syslog daemon. The first daemon
	is waited for, as ever. Once one was lost the write has a timeout: the
	daemon that follows it may be one that doesn't read its port, and the
	caller is in the middle of whatever the program does. After a write
	has timed out the next ones don't wait at all for some seconds, so
	that a program that logs a lot does not wait for each message.
*/
static status_t
write_to_system_logger(port_id port, const syslog_message *message,
	size_t size)
{
	if (!sSystemLoggerLost) {
		status_t status;
		do {
			status = write_port(port, SYSLOG_MESSAGE, message, size);
		} while (status == B_INTERRUPTED);
		return status;
	}

	const int32 now = (int32)(system_time() / 1000000) + 1;
	const int32 full = atomic_get(&sSystemLoggerFull);
	const bigtime_t timeout = full != 0 && now - full < kLoggerFullRetryTime
		? 0 : kLoggerWriteTimeout;

	status_t status;
	do {
		status = write_port_etc(port, SYSLOG_MESSAGE, message, size,
			B_RELATIVE_TIMEOUT, timeout);
	} while (status == B_INTERRUPTED);

	if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
		if (timeout != 0)
			atomic_set(&sSystemLoggerFull, now);
	} else if (full != 0)
		atomic_set(&sSystemLoggerFull, 0);

	return status;
}


/*!	Tells the syslog daemon how many messages of this program it did not
	get while there was none (or none that took them). Called when there is
	a port again; the count is kept if this can't be delivered either.
*/
static void
report_dropped_messages(port_id port, const syslog_message &original)
{
	const int32 dropped = atomic_get_and_set(&sDroppedMessages, 0);
	if (dropped <= 0)
		return;

	char buffer[sizeof(syslog_message) + 128];
	syslog_message &message = *(syslog_message *)&buffer[0];
	message.from = original.from;
	message.when = original.when;
	message.options = original.options;
	message.priority = (original.priority & ~LOG_PRIMASK) | LOG_WARNING;
	strcpy(message.ident, original.ident);
	int length = snprintf(message.message, 128, "syslog: %" B_PRId32
		" messages were not logged while there was no syslog daemon\n",
		dropped);

	if (write_to_system_logger(port, &message,
			sizeof(syslog_message) + length) != B_OK) {
		atomic_add(&sDroppedMessages, dropped);
	}
}


/*!	Creates the message from the given context and sends it to the syslog
	daemon, if the priority mask matches.
	If the message couldn't be delivered, and LOG_CONS was set, it will
	redirect the message to stderr.

	While there is no syslog daemon after one was lost (it is a service,
	and launched again), messages are not kept: with LOG_CONS or LOG_PERROR
	they are on stderr, otherwise they are lost. They are counted, and the
	first message that is delivered again is preceded by one that says how
	many of this program are missing.
*/
static void
send_syslog_message(syslog_context *context, int priority, const char *text,
	va_list args)
{
	int options = context->options;

	// do we have to do anything?
	if ((context->mask & LOG_MASK(SYSLOG_PRIORITY(priority))) == 0)
		return;

	port_id port = get_system_logger_port();
	if ((options & LOG_PERROR) != 0
		|| ((options & LOG_CONS) != 0 && port < B_OK)) {
		// if asked for, print out the (simplified) message on stderr
		message_to_console(context, text, args);
	}
	if (port < B_OK) {
		// apparently, there is no syslog daemon running;
		if (sSystemLoggerLost)
			atomic_add(&sDroppedMessages, 1);
		return;
	}

	// adopt facility from openlog() if not yet set
	if (SYSLOG_FACILITY(priority) == 0)
		priority |= context->facility;

	char buffer[2048];
	syslog_message &message = *(syslog_message *)&buffer[0];

	message.from = find_thread(NULL);
	message.when = real_time_clock();
	message.options = options;
	message.priority = priority;
	strcpy(message.ident, context->ident);

	// (the arguments are needed again if the message goes to the console)
	const int maxLength = sizeof(buffer) - sizeof(syslog_message);
	va_list copy;
	__va_copy(copy, args);
	int length = vsnprintf(message.message, maxLength, text, copy);
	va_end(copy);
	if (length < 0)
		length = 0;
	else if (length >= maxLength)
		length = maxLength - 1;

	// The clamped length always leaves room for one more byte: the newline
	// may replace the terminating null, which the daemon adds back.
	if (length == 0 || message.message[length - 1] != '\n')
		message.message[length++] = '\n';

	// make sure the message gets send (if there is a valid port)
	const size_t size = sizeof(syslog_message) + length;
	if (sSystemLoggerLost)
		report_dropped_messages(port, message);
	status_t status = write_to_system_logger(port, &message, size);

	if (status == B_BAD_PORT_ID) {
		// The syslog daemon we knew is gone. It is a service, and has a
		// new port when it has been launched again: ask for that once.
		// (the flag first: with the port already unknown and the flag not
		// yet set, another thread would look for the daemon as if for the
		// first time, which waits for the launch_daemon without a limit)
		sSystemLoggerLost = true;
		sSystemLoggerPort = -1;
		port = get_system_logger_port();
		if (port >= 0) {
			report_dropped_messages(port, message);
			status = write_to_system_logger(port, &message, size);
		}
	}

	if (status < B_OK && sSystemLoggerLost)
		atomic_add(&sDroppedMessages, 1);

	if (status < B_OK && (options & LOG_CONS) != 0
		&& (options & LOG_PERROR) == 0) {
		// LOG_CONS redirects all output to the console in case contacting
		// the syslog daemon failed
		message_to_console(context, text, args);
	}
}


//	#pragma mark - POSIX API


void
closelog(void)
{
	closelog_thread();
}


void
openlog(const char *ident, int options, int facility)
{
	openlog_thread(ident, options, facility);
}


int
setlogmask(int priorityMask)
{
	return setlogmask_thread(priorityMask);
}


void
syslog(int priority, const char *message, ...)
{
	va_list args;

	va_start(args, message);
	send_syslog_message(get_context(), priority, message, args);
	va_end(args);
}


//	#pragma mark - Be extensions
// ToDo: it would probably be better to export these symbols as weak symbols only


void
closelog_team(void)
{
	// nothing to do here...
}


void
openlog_team(const char *ident, int options, int facility)
{
	if (ident != NULL)
		strlcpy(sTeamContext.ident, ident, sizeof(sTeamContext.ident));

	sTeamContext.options = options;
	sTeamContext.facility = SYSLOG_FACILITY(facility);
}


int
setlogmask_team(int priorityMask)
{
	int oldMask = sTeamContext.mask;

	if (priorityMask != 0)
		sTeamContext.mask = priorityMask;

	return oldMask;
}


void
log_team(int priority, const char *message, ...)
{
	va_list args;

	va_start(args, message);
	send_syslog_message(&sTeamContext, priority, message, args);
	va_end(args);
}


void
closelog_thread(void)
{
	if (sThreadContextSlot < 0)
		return;

	free(tls_get(sThreadContextSlot));
	*tls_address(sThreadContextSlot) = NULL;
}


void
openlog_thread(const char *ident, int options, int facility)
{
	syslog_context *context = get_context();

	if (ident)
		strcpy(context->ident, ident);

	context->options = options;
	context->facility = SYSLOG_FACILITY(facility);
}


int
setlogmask_thread(int priorityMask)
{
	syslog_context *context = get_context();
	int oldMask = context->mask;

	if (priorityMask != 0)
		context->mask = priorityMask;

	return oldMask;
}


void
log_thread(int priority, const char *message, ...)
{
	va_list args;

	va_start(args, message);
	send_syslog_message(get_context(), priority, message, args);
	va_end(args);
}


//	#pragma mark - BSD extensions


void
vsyslog(int priority, const char *message, va_list args)
{
	send_syslog_message(get_context(), priority, message, args);
}


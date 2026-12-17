/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 */


/*!	Tests for the IMAP add-on's connection worker and the lifetime of what it
	shares with other threads (found with Haiku ticket #16939).

	When the subscribed folders change, CheckSubscribedFolders() (on the
	connection worker) redistributes the mailboxes: RemoveAllMailboxes() resets
	the listener of every IMAPFolder and frees its IMAPMailbox, and
	_MailboxFor() creates new ones later. Commands of the running check are
	still queued at that time, and every IMAPFolder::SetListener() call
	started the folder state thread again.

	The test builds IMAPConnectionWorker.cpp, IMAPMailbox.cpp and IMAPFolder.cpp
	with a stub IMAPProtocol and calls them as the worker, the mail_daemon
	looper and IMAPProtocol do, without a server. Objects of the sizes of
	IMAPMailbox and IMAPFolder are allocated in areas of their own, which are
	made inaccessible when they are freed, so a use after free crashes; the
	test catches the crash and reports it as a failure.

	Tests:
	- init: a new worker enqueues the first check of its mailboxes, even in
	  memory that is not zero (as from libroot_debug.so's guarded heap).

	Usage: imap_worker_mailbox_test [test ...]
*/


// Stubs for the add-on's IMAPProtocol and Settings
#define IMAP_PROTOCOL_H
#define SETTINGS_H

#include <MailProtocol.h>
#include <NetworkAddress.h>

#include "Commands.h"


class IMAPConnectionWorker;
class IMAPFolder;
namespace IMAP {
	class Protocol;
}


class Settings {
public:
	BNetworkAddress ServerAddress() const
	{
		return BNetworkAddress();
	}

	bool UseSSL() const
	{
		return false;
	}

	BString Username() const
	{
		return "user";
	}

	BString Password() const
	{
		return "secret";
	}

	int32 BodyFetchLimit() const
	{
		return 4096;
	}

	bool DeleteRemoteWhenLocal() const
	{
		return false;
	}
};


class IMAPProtocol {
public:
	status_t CheckSubscribedFolders(IMAP::Protocol& protocol, bool idle)
	{
		return B_OK;
	}

	void WorkerQuit(IMAPConnectionWorker* worker)
	{
	}

	void MessageStored(IMAPFolder& folder, entry_ref& ref, BFile& stream,
		uint32 fetchFlags, BMessage& attributes)
	{
	}

	status_t UpdateMessageFlags(IMAPFolder& folder, uint32 uid, uint32 flags)
	{
		return B_OK;
	}

	const ::Settings* Settings() const
	{
		return &fSettings;
	}

private:
	::Settings	fSettings;
};


// Everything the add-on sources include, before their members become public
#include <hash_map>
#include <hash_set>
#include <map>
#include <new>
#include <set>
#include <vector>

#include <sys/stat.h>

#include <Autolock.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <Debug.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <fs_attr.h>
#include <Handler.h>
#include <Locker.h>
#include <Messenger.h>
#include <Node.h>
#include <ObjectList.h>
#include <Path.h>
#include <Referenceable.h>
#include <String.h>

#include <AutoDeleter.h>
#include <locks.h>
#include <NodeMessage.h>

#include "Protocol.h"
#include "Response.h"

#define private public
#include "IMAPFolder.h"
#include "IMAPMailbox.h"
#include "IMAPConnectionWorker.h"

#include "IMAPFolder.cpp"
#include "IMAPMailbox.cpp"
#include "IMAPConnectionWorker.cpp"
#undef private


#include <OS.h>

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const uint32 kUIDValidity = 1;
static const char* kBaseDirectory = "/boot/home/imap_worker_mailbox_test";

static int32 sFailures = 0;
static const char* volatile sPhase = "setup";


// #pragma mark - guarded allocations


/*!	Allocations of these sizes get an area of their own. When they are freed,
	the area stays, but cannot be accessed anymore: a use after free crashes
	right away instead of reading memory that looks valid.
*/
static size_t sGuardedSizes[2];
static const int32 kMaxGuarded = 4096;
static struct {
	void*	address;
	area_id	area;
} sGuarded[kMaxGuarded];
static int32 sGuardedCount = 0;
static pthread_mutex_t sGuardLock = PTHREAD_MUTEX_INITIALIZER;


static bool
is_guarded_size(size_t size)
{
	return size != 0 && (size == sGuardedSizes[0] || size == sGuardedSizes[1]);
}


void*
operator new(size_t size)
{
	if (is_guarded_size(size)) {
		pthread_mutex_lock(&sGuardLock);
		if (sGuardedCount < kMaxGuarded) {
			void* address;
			area_id area = create_area("guarded allocation", &address,
				B_ANY_ADDRESS, (size + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1),
				B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
			if (area >= 0) {
				sGuarded[sGuardedCount].address = address;
				sGuarded[sGuardedCount].area = area;
				sGuardedCount++;
				pthread_mutex_unlock(&sGuardLock);
				return address;
			}
		}
		pthread_mutex_unlock(&sGuardLock);
	}

	void* address = malloc(size != 0 ? size : 1);
	if (address == NULL)
		throw std::bad_alloc();
	return address;
}


void
operator delete(void* address) noexcept
{
	if (address == NULL)
		return;

	if (sGuardedCount > 0) {
		pthread_mutex_lock(&sGuardLock);
		for (int32 i = 0; i < sGuardedCount; i++) {
			if (sGuarded[i].address == address) {
				set_area_protection(sGuarded[i].area, 0);
				pthread_mutex_unlock(&sGuardLock);
				return;
			}
		}
		pthread_mutex_unlock(&sGuardLock);
	}

	free(address);
}


void
operator delete(void* address, size_t size) noexcept
{
	operator delete(address);
}


static void
crash_handler(int signal, siginfo_t* info, void* context)
{
	char buffer[256];
	int length = snprintf(buffer, sizeof(buffer), "FAIL %s: %s at %p (use "
		"after free)\n", sPhase, strsignal(signal), info->si_addr);
	write(STDOUT_FILENO, buffer, length);
	_exit(1);
}


// #pragma mark - helpers


static void
fail(const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("FAIL %s: ", sPhase);
	vprintf(format, args);
	printf("\n");
	fflush(stdout);
	va_end(args);
	sFailures++;
}


static void
remove_all(const char* path)
{
	BString command("rm -rf '");
	command << path << "'";
	system(command.String());
}


// #pragma mark - tests


/*!	fSyncPending was not initialized: in memory that was not zero, the worker
	thought a check was still running, and EnqueueCheckMailboxes() never
	enqueued one (the add-on did not download anything under the guarded heap
	of libroot_debug.so).
*/
static void
test_init(IMAPProtocol& protocol, const ::Settings& settings)
{
	sPhase = "init: a new worker in memory that is not zero";

	void* buffer = malloc(sizeof(IMAPConnectionWorker));
	memset(buffer, 0xcc, sizeof(IMAPConnectionWorker));
	IMAPConnectionWorker* worker = new(buffer) IMAPConnectionWorker(protocol,
		settings, true);

	if (worker->fSelectedBox != NULL)
		fail("a new worker has a selected mailbox (%p)", worker->fSelectedBox);

	worker->EnqueueCheckMailboxes();
	int32 count = worker->fPendingCommands.CountItems();
	if (count != 1) {
		fail("the first check of a new worker was not enqueued (%" B_PRId32
			" commands, fSyncPending %" B_PRIu32 ")", count,
			worker->fSyncPending);
	}

	while (!worker->fPendingCommands.IsEmpty())
		delete worker->fPendingCommands.RemoveItemAt(0);
	worker->~IMAPConnectionWorker();
	free(buffer);
}


static bool
selected(int argc, char** argv, const char* test)
{
	if (argc < 2)
		return true;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], test) == 0)
			return true;
	}
	return false;
}


int
main(int argc, char** argv)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = &crash_handler;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);

	sGuardedSizes[0] = sizeof(IMAPMailbox);
	sGuardedSizes[1] = sizeof(IMAPFolder);

	remove_all(kBaseDirectory);
	if (create_directory(kBaseDirectory, 0755) != B_OK) {
		fprintf(stderr, "cannot create %s\n", kBaseDirectory);
		return 2;
	}

	IMAPProtocol protocol;
	const ::Settings& settings = *protocol.Settings();

	struct {
		const char*	name;
		void		(*function)(IMAPProtocol& protocol,
						const ::Settings& settings);
	} tests[] = {
		{ "init", &test_init },
	};
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		if (!selected(argc, argv, tests[i].name))
			continue;

		int32 failuresBefore = sFailures;
		bigtime_t start = system_time();
		tests[i].function(protocol, settings);

		printf("%s %s (%" B_PRId64 " ms)\n",
			sFailures == failuresBefore ? "ok  " : "FAIL", tests[i].name,
			(system_time() - start) / 1000);
		fflush(stdout);
	}

	remove_all(kBaseDirectory);
	printf("%" B_PRId32 " failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

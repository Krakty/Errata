/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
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
	- lifetime: a FetchHeadersCommand that is queued when the worker gives up
	  its mailboxes still uses its IMAPMailbox afterwards.
	- concurrent: the looper (EnqueueFetchBody()) and the worker
	  (CheckMailboxesCommand) ask for the mailbox of the same folder at the
	  same time; both must get the one that is the folder's listener.
	- stale: a folder state read that runs again while the worker deletes
	  messages must not add entries for the deleted files.
	- destroyed: deleting an IMAPFolder waits for its folder state thread.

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
#if __GNUC__ < 3
	// An object allocated here can be deleted in a gcc 2 library (the
	// destructor of a base class there frees the memory), and that does
	// not call the operator delete of this program but free() with the
	// address of the area: "bogus pointer (double free?)". No guarded
	// allocations with gcc 2, the phases themselves run all the same.
	return false;
#else
	return size != 0 && (size == sGuardedSizes[0] || size == sGuardedSizes[1]);
#endif
}


// gcc 2 knows neither noexcept nor an operator new without a specification
#if __GNUC__ < 3
#	define NEW_THROWS throw(std::bad_alloc)
#	define DELETE_THROWS throw()
#else
#	define NEW_THROWS
#	define DELETE_THROWS noexcept
#endif


void*
operator new(size_t size) NEW_THROWS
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
operator delete(void* address) DELETE_THROWS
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
operator delete(void* address, size_t size) DELETE_THROWS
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


class TestListener : public FolderListener {
public:
	virtual uint32 MessageAdded(const MessageToken& fromToken,
		const entry_ref& ref)
	{
		return 0;
	}

	virtual void MessageDeleted(const MessageToken& token)
	{
	}

	virtual void MessageFlagsChanged(const MessageToken& token,
		const entry_ref& ref, uint32 oldFlags, uint32 newFlags)
	{
	}
};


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


static status_t
write_uint32(BNode& node, const char* attribute, uint32 value)
{
	ssize_t written = node.WriteAttr(attribute, B_UINT32_TYPE, 0, &value,
		sizeof(value));
	return written == (ssize_t)sizeof(value) ? B_OK : B_IO_ERROR;
}


/*!	Creates a folder with \a count mail files with the attributes the folder
	state thread reads, with the UIDs 1 to \a count.
*/
static status_t
create_folder(const char* name, uint32 count, entry_ref& ref)
{
	BString path(kBaseDirectory);
	path << "/" << name;
	status_t status = create_directory(path.String(), 0755);
	if (status != B_OK)
		return status;

	BNode folder(path.String());
	write_uint32(folder, kUIDValidityAttribute, kUIDValidity);
	write_uint32(folder, kLastUIDAttribute, count);

	for (uint32 uid = 1; uid <= count; uid++) {
		BString filePath(path);
		filePath << "/mail-" << uid;
		BFile file(filePath.String(),
			B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
		status = file.InitCheck();
		if (status != B_OK)
			return status;

		BString uidString;
		uidString << uid;
		file.WriteAttrString(kUIDAttribute, &uidString);
		write_uint32(file, kUIDValidityAttribute, kUIDValidity);
		write_uint32(file, kFlagsAttribute, IMAP::kSeen);
	}
	return get_ref_for_path(path.String(), &ref);
}


static bool
make_folder(const char* name, uint32 files, entry_ref& ref)
{
	status_t status = create_folder(name, files, ref);
	if (status != B_OK) {
		fail("cannot create the folder %s: %s", name, strerror(status));
		return false;
	}
	return true;
}


static void
wait_for_folder_state(IMAPFolder& folder)
{
	// The folder state thread unlocks this when it is done.
	mutex_lock(&folder.fFolderStateLock);
	mutex_unlock(&folder.fFolderStateLock);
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


/*!	RemoveAllMailboxes() deleted the IMAPMailbox objects while commands of
	the running check that use them were still queued: FetchHeadersCommand
	asks its mailbox for the size of every message it stores.
*/
static void
test_lifetime(IMAPProtocol& protocol, const ::Settings& settings)
{
	sPhase = "lifetime: set up";
	const uint32 files = 20;
	entry_ref directoryRef;
	if (!make_folder("lifetime", files, directoryRef))
		return;

	IMAPFolder folder(protocol, "INBOX", directoryRef);
	if (folder.Init() != B_OK) {
		fail("IMAPFolder::Init() failed");
		return;
	}
	folder.SetUIDValidity(kUIDValidity);

	IMAPConnectionWorker worker(protocol, settings, true);
	worker.AddMailbox(&folder);

	// CheckMailboxesCommand: the mailbox learns the message sizes, and a
	// FetchHeadersCommand is queued for the new messages
	IMAPMailbox* mailbox = worker._MailboxFor(folder);
	wait_for_folder_state(folder);

	uint32 uid = files + 1;
	mailbox->AddMessageEntry(0, uid, 0, 100000);
	IMAP::MessageUIDList uids;
	uids.push_back(uid);
	FetchHeadersCommand* command = new FetchHeadersCommand(folder, *mailbox,
		uids, settings.BodyFetchLimit());

	// The subscribed folders change (CheckSubscribedFolders())
	worker.RemoveAllMailboxes();
	worker.AddMailbox(&folder);
	wait_for_folder_state(folder);

	// The header arrives
	sPhase = "lifetime: FetchHeadersCommand after RemoveAllMailboxes()";
	char header[] = "Subject: test\r\n\r\n";
	BMemoryIO stream(header, sizeof(header) - 1);
	size_t length = sizeof(header) - 1;
	command->FetchData(IMAP::kFetchHeader | IMAP::kFetchFlags, stream,
		length);
	command->FetchedData(IMAP::kFetchHeader | IMAP::kFetchFlags, uid, 0);

	if (!command->fFetchBodies.empty()) {
		fail("the body of a message of 100000 bytes would be fetched (limit "
			"%" B_PRId32 " bytes)", settings.BodyFetchLimit());
	}
	delete command;

	sPhase = "lifetime: clean up";
	worker.RemoveAllMailboxes();
	wait_for_folder_state(folder);
}


struct MailboxForArguments {
	IMAPConnectionWorker*	worker;
	IMAPFolder*				folder;
	sem_id					start;
	IMAPMailbox*			mailbox;
};


static status_t
mailbox_for_thread(void* _arguments)
{
	MailboxForArguments* arguments = (MailboxForArguments*)_arguments;
	acquire_sem(arguments->start);
	arguments->mailbox = arguments->worker->_MailboxFor(*arguments->folder);
	return B_OK;
}


/*!	_MailboxFor() creates the mailbox of a folder when it is first asked for
	it after a redistribution. The mail_daemon looper (EnqueueFetchBody(), when
	Mail asks for a body) called it without any lock, at the same time as the
	worker: both created a mailbox and made it the folder's listener.
*/
static void
test_concurrent(IMAPProtocol& protocol, const ::Settings& settings)
{
	sPhase = "concurrent: set up";
	const int32 rounds = 200;
	entry_ref directoryRef;
	if (!make_folder("concurrent", 10, directoryRef))
		return;

	IMAPFolder folder(protocol, "INBOX", directoryRef);
	if (folder.Init() != B_OK) {
		fail("IMAPFolder::Init() failed");
		return;
	}
	folder.SetUIDValidity(kUIDValidity);

	IMAPConnectionWorker worker(protocol, settings, true);
	sem_id start = create_sem(0, "start");

	sPhase = "concurrent: looper and worker ask for the same mailbox";
	int32 different = 0;
	int32 notListener = 0;
	for (int32 round = 0; round < rounds; round++) {
		worker.RemoveAllMailboxes();
		worker.AddMailbox(&folder);

		MailboxForArguments arguments[2];
		thread_id threads[2];
		for (int32 i = 0; i < 2; i++) {
			arguments[i].worker = &worker;
			arguments[i].folder = &folder;
			arguments[i].start = start;
			arguments[i].mailbox = NULL;
			threads[i] = spawn_thread(&mailbox_for_thread,
				i == 0 ? "looper" : "worker", B_NORMAL_PRIORITY,
				&arguments[i]);
			resume_thread(threads[i]);
		}
		release_sem_etc(start, 2, 0);
		for (int32 i = 0; i < 2; i++)
			wait_for_thread(threads[i], NULL);

		if (arguments[0].mailbox != arguments[1].mailbox)
			different++;
		if (folder.fListener != arguments[1].mailbox
			|| worker.fMailboxes[&folder] != folder.fListener) {
			notListener++;
		}
	}
	if (different > 0) {
		fail("in %" B_PRId32 " of %" B_PRId32 " rounds, the looper and the "
			"worker got different mailboxes for the same folder", different,
			rounds);
	}
	if (notListener > 0) {
		fail("in %" B_PRId32 " of %" B_PRId32 " rounds, the worker's mailbox "
			"is not the folder's listener", notListener, rounds);
	}

	sPhase = "concurrent: clean up";
	worker.RemoveAllMailboxes();
	wait_for_folder_state(folder);
	delete_sem(start);
}


/*!	SetListener() started the folder state thread again on every call, also
	after the folder state had been read. Such a thread read a file, and then
	added it to the maps after the worker had deleted it.
*/
static void
test_stale(IMAPProtocol& protocol, const ::Settings& settings)
{
	sPhase = "stale: set up";
	const uint32 files = 500;
	entry_ref directoryRef;
	if (!make_folder("stale", files, directoryRef))
		return;

	TestListener listener;
	IMAPFolder folder(protocol, "INBOX", directoryRef);
	if (folder.Init() != B_OK) {
		fail("IMAPFolder::Init() failed");
		return;
	}
	folder.SetUIDValidity(kUIDValidity);
	folder.SetListener(&listener);
	wait_for_folder_state(folder);

	// The worker redistributes its mailboxes while it deletes the messages
	// that are gone from the server: hold the folder lock, so that a folder
	// state thread stops right after it read the first file.
	sPhase = "stale: folder state read again while messages are deleted";
	folder.fLock.Lock();
	folder.SetListener(NULL);

	bigtime_t timeout = system_time() + 2000000;
	while (folder.fLock.CountLockRequests() < 2 && system_time() < timeout)
		snooze(1000);
	bool restarted = folder.fLock.CountLockRequests() >= 2;

	for (uint32 uid = 1; uid <= files; uid++)
		folder._DeleteLocalMessage(uid);
	folder.fLock.Unlock();
	wait_for_folder_state(folder);
	folder.SetListener(&listener);

	int32 stale = 0;
	BAutolock locker(folder.fLock);
	IMAPFolder::UIDToRefMap::const_iterator iterator = folder.fRefMap.begin();
	for (; iterator != folder.fRefMap.end(); iterator++) {
		BEntry entry(&iterator->second);
		if (!entry.Exists())
			stale++;
	}
	locker.Unlock();

	printf("     folder state read again: %s, %" B_PRIuSIZE " entries left\n",
		restarted ? "yes" : "no", folder.fRefMap.size());
	if (stale > 0) {
		fail("%" B_PRId32 " entries refer to deleted files", stale);
	}

	sPhase = "stale: clean up";
	folder.SetListener(NULL);
	wait_for_folder_state(folder);
}


/*!	~IMAPFolder() waited for the folder state thread only while the first
	read was running and the folder had a listener. A thread started by a
	later SetListener() call, or one whose folder had no listener anymore,
	went on reading the freed folder.
*/
static void
test_destroyed(IMAPProtocol& protocol, const ::Settings& settings)
{
	sPhase = "destroyed: set up";
	entry_ref directoryRef;
	if (!make_folder("destroyed", 3000, directoryRef))
		return;

	TestListener listener;

	// The mailboxes were redistributed (RemoveAllMailboxes()) after the
	// folder state was read; then the account goes away.
	sPhase = "destroyed: folder deleted after a redistribution";
	IMAPFolder* folder = new IMAPFolder(protocol, "INBOX", directoryRef);
	if (folder->Init() != B_OK) {
		fail("IMAPFolder::Init() failed");
		return;
	}
	folder->SetUIDValidity(kUIDValidity);
	folder->SetListener(&listener);
	wait_for_folder_state(*folder);
	folder->SetListener(NULL);
	delete folder;
	snooze(1000000);

	// The mailboxes were redistributed while the folder state was read for
	// the first time.
	sPhase = "destroyed: folder deleted while it is read the first time";
	folder = new IMAPFolder(protocol, "INBOX", directoryRef);
	if (folder->Init() != B_OK) {
		fail("IMAPFolder::Init() failed");
		return;
	}
	folder->SetUIDValidity(kUIDValidity);
	folder->SetListener(&listener);
	folder->SetListener(NULL);
	delete folder;
	snooze(1000000);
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
		{ "lifetime", &test_lifetime },
		{ "concurrent", &test_concurrent },
		{ "stale", &test_stale },
		{ "destroyed", &test_destroyed },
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

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku tickets #16939 and #12733: the mail_daemon crashed in the IMAP
	add-on, in hash table code under IMAPFolder.

	IMAPFolder keeps two hash maps, from UIDs to mail files (fRefMap) and to
	flags (fFlagsMap). The connection worker changed them without the folder
	lock when it stored a message (MessageStored()) or deleted one
	(_DeleteLocalMessage()), while the folder state thread inserted into them
	under the lock. That thread does not only run once at start: every
	SetListener() call starts it again, and the worker calls SetListener()
	when it redistributes its mailboxes (RemoveAllMailboxes() and
	_MailboxFor(), after the subscribed folders changed). Then the folder
	state is already marked as read, so the worker goes on storing and
	deleting messages while the new thread fills the same maps.

	This test runs IMAPFolder.cpp itself, with a stub IMAPProtocol: it starts
	the folder state thread the way the worker does, and stores and deletes
	messages as the worker does at the same time. It fails if
	- a map changed without the folder lock (IMAPFolder.cpp is compiled with
	  IMAP_FOLDER_CHECK_LOCKING, and the check reports here instead of calling
	  debugger()),
	- a stored message cannot be found, or
	- a map is corrupted (its size differs from its element count, or it
	  holds a UID twice).
	Without the lock, the second and third happen in a few rounds on a
	machine with more than one CPU (when the worker grows a map while the
	folder state thread inserts into it); the test may also crash.

	Usage: imap_folder_lock_test [rounds] [files] [stores] [directory]
*/


// Stub for the add-on's IMAPProtocol: IMAPFolder only reports to it.
#define IMAP_PROTOCOL_H
#define SETTINGS_H

#include <MailProtocol.h>

#include "Commands.h"


class IMAPFolder;


class Settings {
public:
	bool DeleteRemoteWhenLocal() const
	{
		return false;
	}
};


class IMAPProtocol {
public:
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


static int32 sLockViolations = 0;

#define IMAP_FOLDER_CHECK_LOCKING 1
#define IMAP_FOLDER_LOCK_VIOLATION(function) \
	atomic_add(&sLockViolations, 1)


// The test looks at the folder's maps and locks.
#include <hash_map>
#include <hash_set>
#include <vector>

#include <sys/stat.h>

#include <Entry.h>
#include <Handler.h>
#include <Locker.h>
#include <Node.h>
#include <String.h>

#include <locks.h>

#define private public
#include "IMAPFolder.h"
#undef private

#include "IMAPFolder.cpp"


#include <set>

#include <DataIO.h>
#include <Directory.h>
#include <File.h>
#include <Path.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const uint32 kUIDValidity = 1;
static const bigtime_t kPhaseTimeout = 300000000;
static int32 sFailures = 0;
static const char* volatile sPhase = "setup";
static int32 volatile sRound = 0;
static bigtime_t volatile sPhaseStart = 0;


static void
set_phase(const char* phase)
{
	sPhase = phase;
	sPhaseStart = system_time();
}


/*!	A corrupted hash map can make a lookup loop forever: this reports which
	phase did not end, and fails the test.
*/
static status_t
watchdog(void*)
{
	while (true) {
		snooze(1000000);
		if (sPhaseStart != 0 && system_time() - sPhaseStart > kPhaseTimeout) {
			printf("FAIL round %" B_PRId32 ": %s did not end in %d s (a "
				"corrupted hash map loops)\n", sRound, sPhase,
				(int)(kPhaseTimeout / 1000000));
			fflush(stdout);
			_exit(3);
		}
	}
	return B_OK;
}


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
	printf("FAIL ");
	vprintf(format, args);
	printf("\n");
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


/*!	Creates \a count mail files with the attributes IMAPFolder reads back in
	its folder state thread, with the UIDs 1 to \a count.
*/
static status_t
create_mails(const char* directory, uint32 count)
{
	BNode folder(directory);
	write_uint32(folder, kUIDValidityAttribute, kUIDValidity);
	write_uint32(folder, kLastUIDAttribute, count);

	for (uint32 uid = 1; uid <= count; uid++) {
		BString path(directory);
		path << "/mail-" << uid;
		BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
		status_t status = file.InitCheck();
		if (status != B_OK)
			return status;

		BString uidString;
		uidString << uid;
		file.WriteAttrString(kUIDAttribute, &uidString);
		write_uint32(file, kUIDValidityAttribute, kUIDValidity);
		write_uint32(file, kFlagsAttribute, IMAP::kSeen);
	}
	return B_OK;
}


template<typename Map>
static bool
check_map(const char* name, Map& map, int32 round)
{
	size_t count = 0;
	std::set<uint32> uids;
	for (typename Map::const_iterator iterator = map.begin();
			iterator != map.end(); iterator++) {
		if (!uids.insert(iterator->first).second) {
			fail("round %" B_PRId32 ": %s holds UID %" B_PRIu32 " twice",
				round, name, iterator->first);
			return false;
		}
		count++;
		if (count > map.size() + 1000000)
			break;
	}
	if (count != map.size()) {
		fail("round %" B_PRId32 ": %s has %" B_PRIuSIZE " elements, size() "
			"says %" B_PRIuSIZE, round, name, count, map.size());
		return false;
	}
	return true;
}


/*!	Starts the folder state thread again, as the connection worker does when
	it redistributes its mailboxes: RemoveAllMailboxes() resets the listener,
	_MailboxFor() sets a new one. Returns while the last thread is running.
	Since the folder state is read only once, this only resets and sets the
	listener; the worker's changes still must take the folder lock.
*/
static void
restart_folder_state(IMAPFolder& folder, FolderListener& listener)
{
	folder.SetListener(NULL);
	folder.SetListener(&listener);
}


static void
wait_for_folder_state(IMAPFolder& folder)
{
	// The folder state thread unlocks this when it is done.
	mutex_lock(&folder.fFolderStateLock);
	mutex_unlock(&folder.fFolderStateLock);
}


static void
run_round(IMAPProtocol& protocol, const entry_ref& directoryRef,
	uint32 files, uint32 stores, int32 round)
{
	TestListener listener;
	IMAPFolder folder(protocol, "INBOX", directoryRef);
	if (folder.Init() != B_OK) {
		fail("round %" B_PRId32 ": IMAPFolder::Init() failed", round);
		return;
	}
	folder.SetUIDValidity(kUIDValidity);

	// The first folder state read, as at start (the worker waits for it)
	folder.SetListener(&listener);
	wait_for_folder_state(folder);

	// New headers arrive while the folder state is read again
	set_phase("storing while the folder state is read");
	restart_folder_state(folder, listener);

	uint32 firstUID = files + 1;
	char header[] = "Subject: test\r\n\r\n";
	for (uint32 i = 0; i < stores; i++) {
		uint32 uid = firstUID + i;
		BMemoryIO stream(header, sizeof(header) - 1);
		size_t length = sizeof(header) - 1;
		entry_ref ref;
		BFile file;
		status_t status = folder.StoreMessage(
			IMAP::kFetchHeader | IMAP::kFetchFlags, stream, length, ref, file);
		if (status != B_OK) {
			fail("round %" B_PRId32 ": StoreMessage(): %s", round,
				strerror(status));
			break;
		}
		folder.MessageStored(ref, file, IMAP::kFetchHeader | IMAP::kFetchFlags,
			uid, 0);
	}
	wait_for_folder_state(folder);

	set_phase("checking the maps after storing");
	check_map("fRefMap", folder.fRefMap, round);
	check_map("fFlagsMap", folder.fFlagsMap, round);

	int32 lost = 0;
	for (uint32 uid = 1; uid < firstUID + stores; uid++) {
		entry_ref ref;
		if (folder.GetMessageEntryRef(uid, ref) != B_OK)
			lost++;
	}
	if (lost > 0) {
		fail("round %" B_PRId32 ": %" B_PRId32 " of %" B_PRIu32 " messages "
			"cannot be found", round, lost, firstUID + stores - 1);
	}

	// The server no longer has the new messages: the worker deletes them,
	// while the folder state is read again
	set_phase("deleting while the folder state is read");
	for (uint32 uid = 1; uid <= files; uid++)
		folder.SyncMessageFlags(uid, IMAP::kSeen);

	restart_folder_state(folder, listener);
	folder.MessageEntriesFetched();
	wait_for_folder_state(folder);

	set_phase("checking the maps after deleting");
	check_map("fRefMap", folder.fRefMap, round);
	check_map("fFlagsMap", folder.fFlagsMap, round);

	// Remove what the folder state thread found again of the deleted files
	BDirectory directory(&directoryRef);
	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		char name[B_FILE_NAME_LENGTH];
		if (entry.GetName(name) == B_OK && strncmp(name, "mail-", 5) != 0)
			entry.Remove();
	}
}


int
main(int argc, char** argv)
{
	// With 24500 messages on disk, the hash maps have 24593 buckets, and the
	// first stored messages make them grow while the folder state thread is
	// still reading the folder.
	int32 rounds = argc > 1 ? atol(argv[1]) : 10;
	uint32 files = argc > 2 ? strtoul(argv[2], NULL, 0) : 24500;
	uint32 stores = argc > 3 ? strtoul(argv[3], NULL, 0) : 500;
	const char* path = argc > 4 ? argv[4] : "/boot/home/imap_folder_lock_test";

	BEntry existing(path);
	if (existing.Exists()) {
		BString command("rm -rf '");
		command << path << "'";
		system(command.String());
	}
	if (create_directory(path, 0755) != B_OK) {
		fprintf(stderr, "cannot create %s\n", path);
		return 2;
	}
	status_t status = create_mails(path, files);
	if (status != B_OK) {
		fprintf(stderr, "cannot create mails: %s\n", strerror(status));
		return 2;
	}

	entry_ref directoryRef;
	get_ref_for_path(path, &directoryRef);

	resume_thread(spawn_thread(&watchdog, "watchdog", B_NORMAL_PRIORITY,
		NULL));

	IMAPProtocol protocol;
	for (int32 round = 1; round <= rounds; round++) {
		sRound = round;
		bigtime_t start = system_time();
		set_phase("reading the folder state");
		int32 failuresBefore = sFailures;
		int32 violationsBefore = sLockViolations;
		run_round(protocol, directoryRef, files, stores, round);
		if (sLockViolations != violationsBefore) {
			fail("round %" B_PRId32 ": %" B_PRId32 " folder map changes "
				"without the folder lock", round,
				sLockViolations - violationsBefore);
		}
		printf("%s round %" B_PRId32 " (%" B_PRId64 " ms)\n",
			sFailures == failuresBefore ? "ok  " : "FAIL", round,
			(system_time() - start) / 1000);
		fflush(stdout);
	}

	sPhaseStart = 0;
	BString command("rm -rf '");
	command << path << "'";
	system(command.String());

	printf("%" B_PRId32 " failure(s), %" B_PRId32 " unlocked map change(s) "
		"in %" B_PRId32 " rounds\n", sFailures, sLockViolations, rounds);
	return sFailures == 0 ? 0 : 1;
}

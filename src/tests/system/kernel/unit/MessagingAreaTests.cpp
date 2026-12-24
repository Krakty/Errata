/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "MessagingAreaTests.h"

#include <string.h>

#include <KernelExport.h>

#include <sem.h>
#include <team.h>

#include <MessagingServiceDefs.h>

#include "MessagingService.h"
#include "Test.h"


/*!	Tests what the kernel's messaging service does with an area whose
	header and commands were written by somebody else: the server (the
	registrar) has the areas mapped writable. An area of its own is used,
	the service does not know it.
*/
class MessagingAreaTest : public StandardTestDelegate {
public:
	MessagingAreaTest()
		:
		fArea(NULL),
		fHeader(NULL),
		fSize(0)
	{
	}

	virtual status_t Setup(TestContext& context)
	{
		fArea = MessagingArea::Create(-1, -1);
		if (fArea == NULL)
			return B_NO_MEMORY;

		area_info info;
		status_t status = get_area_info(fArea->ID(), &info);
		if (status != B_OK) {
			delete fArea;
			fArea = NULL;
			return status;
		}

		fHeader = (messaging_area_header*)info.address;
		fSize = fArea->Size();
		return B_OK;
	}

	virtual void Cleanup(TestContext& context, bool setupOK)
	{
		delete fArea;
		fArea = NULL;
	}

	/*!	An offset near INT32_MAX is aligned and not in the header, and the
		end of a command there, computed as a sum, is negative.
	*/
	bool TestCommandOffsets(TestContext& context)
	{
		const int32 offsets[] = {
			0x7ffffff4, 0x7ffffff8, 0x7ffffffc,
			0x7ffffff0, 0x40000000,
			fSize, fSize - 4, fSize - 8, fSize + 4096,
			0, 4, (int32)sizeof(messaging_area_header) - 4,
			(int32)sizeof(messaging_area_header) + 1,
			(int32)sizeof(messaging_area_header) + 2,
			-4, -(int32)sizeof(messaging_command), (int32)0x80000000
		};

		for (size_t i = 0; i < B_COUNT_OF(offsets); i++) {
			// a new server finds the list
			_SetList(1, offsets[i], offsets[i]);
			int32 count = fArea->Adopt(-1, -1);
			TEST_ASSERT_PRINT(count == 0, "Adopt() with a command at %#"
				B_PRIx32 ": %" B_PRId32 " commands", offsets[i], count);
			TEST_ASSERT_PRINT(fHeader->command_count == 0
					&& fHeader->first_command == 0
					&& fHeader->last_command == 0,
				"Adopt() with a command at %#" B_PRIx32 " left the list",
				offsets[i]);

			// the kernel adds a command to the list
			_SetList(1, offsets[i], offsets[i]);
			bool wasEmpty;
			void* data = fArea->AllocateCommand(0, 16, wasEmpty);
			TEST_ASSERT_PRINT(data == NULL, "AllocateCommand() with a "
				"command at %#" B_PRIx32 ": %p", offsets[i], data);

			// a valid first command and such a last one
			_InitCommand(kFirstOffset, sizeof(messaging_command), 0);
			_SetList(2, kFirstOffset, offsets[i]);
			data = fArea->AllocateCommand(0, 16, wasEmpty);
			TEST_ASSERT_PRINT(data == NULL, "AllocateCommand() with the "
				"last command at %#" B_PRIx32 ": %p", offsets[i], data);

			// ... and one the first command points to
			_InitCommand(kFirstOffset, sizeof(messaging_command),
				offsets[i]);
			_SetList(2, kFirstOffset, kFirstOffset + 64);
			count = fArea->Adopt(-1, -1);
			TEST_ASSERT_PRINT(count == 0, "Adopt() with a next command at %#"
				B_PRIx32 ": %" B_PRId32 " commands", offsets[i], count);
		}

		return true;
	}

	/*!	A size near INT32_MAX becomes negative when it is aligned, or when
		the offset is added.
	*/
	bool TestCommandSizes(TestContext& context)
	{
		const int32 left = fSize - kFirstOffset;
		const int32 sizes[] = {
			0x7fffffff, 0x7ffffffe, 0x7ffffffd, 0x7ffffffc,
			0x7fffffff - kFirstOffset, 0x7fffffff - kFirstOffset + 1,
			left + 1, left + 4, fSize, 2 * fSize,
			0, 4, (int32)sizeof(messaging_command) - 1,
			-1, -(int32)sizeof(messaging_command), (int32)0x80000000
		};

		for (size_t i = 0; i < B_COUNT_OF(sizes); i++) {
			_InitCommand(kFirstOffset, sizes[i], 0);
			_SetList(1, kFirstOffset, kFirstOffset);
			int32 count = fArea->Adopt(-1, -1);
			TEST_ASSERT_PRINT(count == 0, "Adopt() with a command of %#"
				B_PRIx32 " bytes: %" B_PRId32 " commands", sizes[i], count);

			_InitCommand(kFirstOffset, sizes[i], 0);
			_SetList(1, kFirstOffset, kFirstOffset);
			bool wasEmpty;
			void* data = fArea->AllocateCommand(0, 16, wasEmpty);
			TEST_ASSERT_PRINT(data == NULL, "AllocateCommand() after a "
				"command of %#" B_PRIx32 " bytes: %p", sizes[i], data);
		}

		// the sizes that do fit
		const int32 validSizes[] = {
			(int32)sizeof(messaging_command),
			(int32)sizeof(messaging_command) + 1, left - 3, left
		};
		for (size_t i = 0; i < B_COUNT_OF(validSizes); i++) {
			_InitCommand(kFirstOffset, validSizes[i], 0);
			_SetList(1, kFirstOffset, kFirstOffset);
			int32 count = fArea->Adopt(-1, -1);
			TEST_ASSERT_PRINT(count == 1, "Adopt() with a command of %"
				B_PRId32 " bytes: %" B_PRId32 " commands", validSizes[i],
				count);
		}

		return true;
	}

	/*!	Lists that are in order are kept, with the number of commands they
		really have; one that does not end is dropped.
	*/
	bool TestCommandLists(TestContext& context)
	{
		// two commands, and a count that is wrong
		_InitCommand(kFirstOffset, 32, kFirstOffset + 32);
		_InitCommand(kFirstOffset + 32, 64, 0);
		_SetList(77, kFirstOffset, kFirstOffset + 32);
		int32 count = fArea->Adopt(-1, -1);
		TEST_ASSERT_PRINT(count == 2 && fHeader->command_count == 2,
			"Adopt() with two commands: %" B_PRId32, count);
		TEST_ASSERT(fHeader->lock_counter == 0);

		// the kernel can add a third one after them
		TEST_ASSERT(fArea->Lock());
		bool wasEmpty = true;
		void* data = fArea->AllocateCommand(0, 16, wasEmpty);
		const int32 thirdOffset = kFirstOffset + 32 + 64;
		TEST_ASSERT_PRINT(data != NULL && !wasEmpty
				&& fHeader->command_count == 3
				&& fHeader->last_command == thirdOffset
				&& (addr_t)data == (addr_t)fHeader + thirdOffset
					+ sizeof(messaging_command),
			"AllocateCommand() after two commands: %p, last command %"
			B_PRId32, data, fHeader->last_command);
		fArea->Unlock();

		// a command that is its own successor, and is not the last one
		_InitCommand(kFirstOffset, 32, kFirstOffset);
		_SetList(2, kFirstOffset, kFirstOffset + 32);
		count = fArea->Adopt(-1, -1);
		TEST_ASSERT_PRINT(count == 0, "Adopt() with a list that does not "
			"end: %" B_PRId32 " commands", count);

		// The server takes a command off the list by decrementing the count
		// first: if that was all it got to do with the only command, the
		// command is still on the list.
		_InitCommand(kFirstOffset, 32, 0);
		_SetList(0, kFirstOffset, kFirstOffset);
		count = fArea->Adopt(-1, -1);
		TEST_ASSERT_PRINT(count == 1 && fHeader->command_count == 1
				&& fHeader->first_command == (int32)kFirstOffset,
			"Adopt() with a count of 0 and a first command: %" B_PRId32
			" commands", count);

		// an empty area is empty
		_SetList(0, 0, 0);
		count = fArea->Adopt(-1, -1);
		TEST_ASSERT_PRINT(count == 0, "Adopt() of an empty area: %" B_PRId32
			" commands", count);
		TEST_ASSERT(fArea->Lock());
		data = fArea->AllocateCommand(0, 16, wasEmpty);
		TEST_ASSERT_PRINT(data != NULL && wasEmpty
				&& fHeader->command_count == 1
				&& fHeader->first_command == (int32)kFirstOffset,
			"AllocateCommand() in an empty area: %p", data);
		fArea->Unlock();

		// a count that is negative is no command
		_SetList(-1, 0, 0);
		TEST_ASSERT(fArea->IsEmpty());

		return true;
	}

	/*!	The only command of a server that ended while it was taking it
		(the count is 0, the command still first) is kept until the next
		server registers, whatever is sent in between: a new command goes
		behind it, the area does not count as empty, and Adopt() finds both.
	*/
	bool TestOnlyCommandKept(TestContext& context)
	{
		_SetList(0, 0, 0);
		TEST_ASSERT(fArea->Adopt(-1, -1) == 0);

		const int32 firstSize = 48;
		_InitCommand(kFirstOffset, firstSize, 0);
		messaging_command* first
			= (messaging_command*)((uint8*)fHeader + kFirstOffset);
		first->command = 0x4b454550;
		memset(first + 1, 0xa5, firstSize - sizeof(messaging_command));
		_SetList(0, kFirstOffset, kFirstOffset);

		TEST_ASSERT_PRINT(!fArea->IsEmpty(), "an area with a count of 0 and "
			"a first command at %d counts as empty", (int)kFirstOffset);

		// no server: the lock can't be had, and the kernel goes on anyway
		bool wasEmpty = true;
		void* data = fArea->AllocateCommand(1, 16, wasEmpty);
		const int32 secondOffset = kFirstOffset + firstSize;
		TEST_ASSERT_PRINT(data != NULL && !wasEmpty
				&& (addr_t)data == (addr_t)fHeader + secondOffset
					+ sizeof(messaging_command),
			"AllocateCommand() with a count of 0 and a first command: %p "
			"(the area is at %p), was empty: %d", data, fHeader,
			(int)wasEmpty);
		TEST_ASSERT_PRINT(fHeader->first_command == (int32)kFirstOffset
				&& fHeader->last_command == secondOffset
				&& first->next_command == secondOffset
				&& first->command == 0x4b454550
				&& first->size == firstSize,
			"the first command afterwards: first %" B_PRId32 ", last %"
			B_PRId32 ", next %" B_PRId32 ", command %#" B_PRIx32,
			fHeader->first_command, fHeader->last_command,
			first->next_command, first->command);
		const uint8* bytes = (const uint8*)(first + 1);
		for (size_t i = 0; i < firstSize - sizeof(messaging_command); i++) {
			TEST_ASSERT_PRINT(bytes[i] == 0xa5, "byte %d of the data of the "
				"first command is %#x", (int)i, bytes[i]);
		}

		// a second command sent meanwhile
		data = fArea->AllocateCommand(2, 16, wasEmpty);
		TEST_ASSERT(data != NULL && !wasEmpty);
		TEST_ASSERT(!fArea->IsEmpty());

		// the next server gets all three, the kept one first
		int32 count = fArea->Adopt(-1, -1);
		TEST_ASSERT_PRINT(count == 3 && fHeader->command_count == 3
				&& fHeader->first_command == (int32)kFirstOffset,
			"Adopt() after two commands were added to the kept one: %"
			B_PRId32 " commands, first at %" B_PRId32, count,
			fHeader->first_command);

		return true;
	}

	/*!	The size of the data of a new command comes from the kernel itself,
		but it is a sum: one near INT32_MAX is negative once the size of the
		command header is added.
	*/
	bool TestDataSizes(TestContext& context)
	{
		const int32 maxDataSize = fSize - kFirstOffset
			- (int32)sizeof(messaging_command);
		const int32 sizes[] = {
			0x7fffffff, 0x7ffffffe, 0x7ffffffc,
			0x7fffffff - (int32)sizeof(messaging_command),
			0x7fffffff - (int32)sizeof(messaging_command) + 1,
			0x40000000, fSize, maxDataSize + 1,
			-1, -(int32)sizeof(messaging_command), (int32)0x80000000
		};

		for (size_t i = 0; i < B_COUNT_OF(sizes); i++) {
			TEST_ASSERT_PRINT(!MessagingArea::CheckCommandSize(sizes[i]),
				"CheckCommandSize() takes %#" B_PRIx32, sizes[i]);

			_SetList(0, 0, 0);
			TEST_ASSERT(fArea->Adopt(-1, -1) == 0);
			TEST_ASSERT(fArea->Lock());
			bool wasEmpty;
			void* data = fArea->AllocateCommand(0, sizes[i], wasEmpty);
			fArea->Unlock();
			TEST_ASSERT_PRINT(data == NULL && fHeader->command_count == 0,
				"AllocateCommand() with %#" B_PRIx32 " bytes of data: %p, %"
				B_PRId32 " commands", sizes[i], data, fHeader->command_count);
		}

		// the sizes that do fit
		const int32 validSizes[] = { 0, 1, 16, maxDataSize - 1, maxDataSize };
		for (size_t i = 0; i < B_COUNT_OF(validSizes); i++) {
			TEST_ASSERT_PRINT(MessagingArea::CheckCommandSize(validSizes[i]),
				"CheckCommandSize() refuses %" B_PRId32, validSizes[i]);

			_SetList(0, 0, 0);
			TEST_ASSERT(fArea->Adopt(-1, -1) == 0);
			TEST_ASSERT(fArea->Lock());
			bool wasEmpty = false;
			void* data = fArea->AllocateCommand(0, validSizes[i], wasEmpty);
			fArea->Unlock();
			TEST_ASSERT_PRINT(data != NULL && wasEmpty
					&& fHeader->command_count == 1,
				"AllocateCommand() with %" B_PRId32 " bytes of data: %p",
				validSizes[i], data);
		}

		return true;
	}

private:
	void _SetList(int32 count, int32 first, int32 last)
	{
		fHeader->command_count = count;
		fHeader->first_command = first;
		fHeader->last_command = last;
	}

	void _InitCommand(int32 offset, int32 size, int32 next)
	{
		messaging_command* command
			= (messaging_command*)((uint8*)fHeader + offset);
		command->next_command = next;
		command->command = 0;
		command->size = size;
	}

private:
	// sizeof(messaging_area_header), which is aligned
	enum { kFirstOffset = 28 };

	MessagingArea*			fArea;
	messaging_area_header*	fHeader;
	int32					fSize;
};


/*!	The server of the messaging service is a team, and exec() keeps the
	ID of a team while it replaces the program: what runs afterwards has
	not registered, and is not to be given the areas
	(_user_clone_messaging_area() asks MessagingService::IsServer()).

	Two steps on a service of the test's own, to be run by one team with
	an exec() in between (messaging_server_exec_test does that): Register
	makes the calling team the server, AfterExec checks that the same team
	is not taken for the server anymore.
*/
class MessagingServerTest : public StandardTestDelegate {
public:
	bool Register(TestContext& context)
	{
		if (sService != NULL) {
			delete_sem(sLockSem);
			delete_sem(sCounterSem);
			delete sService;
			sService = NULL;
		}

		const team_id team = team_get_current_team_id();
		TEST_ASSERT_PRINT(team != team_get_kernel_team_id(),
			"to be run by a userland team, not by %" B_PRId32, team);

		sService = new(std::nothrow) MessagingService;
		TEST_ASSERT(sService != NULL && sService->InitCheck() == B_OK);
		TEST_ASSERT_PRINT(!sService->IsServer(team) && !sService->IsServer(-1),
			"team %" B_PRId32 " or -1 is the server before any registered",
			team);

		// the semaphores of a server belong to its team
		sLockSem = create_sem_etc(0, "test messaging lock", team);
		sCounterSem = create_sem_etc(0, "test messaging counter", team);
		TEST_ASSERT(sLockSem >= 0 && sCounterSem >= 0);

		TEST_ASSERT(sService->Lock());
		area_id area = -1;
		status_t status = sService->RegisterService(sLockSem, sCounterSem,
			area);
		sService->Unlock();
		TEST_ASSERT_PRINT(status == B_OK && area >= 0,
			"RegisterService(): %s", strerror(status));

		sTeam = team;
		TEST_ASSERT_PRINT(sService->ServerTeam() == team
				&& sService->IsServer(team),
			"team %" B_PRId32 " has registered, the server team is %"
			B_PRId32 ", IsServer(): %d", team, sService->ServerTeam(),
			(int)sService->IsServer(team));
		TEST_ASSERT(!sService->IsServer(team + 1)
			&& !sService->IsServer(team_get_kernel_team_id()));
		context.Print("team %" B_PRId32 " is the server\n", team);

		return true;
	}

	bool AfterExec(TestContext& context)
	{
		TEST_ASSERT_PRINT(sService != NULL, "run Register first");

		const team_id team = team_get_current_team_id();
		TEST_ASSERT_PRINT(team == sTeam && sService->ServerTeam() == team,
			"to be run by the team that registered (%" B_PRId32 "), not by %"
			B_PRId32, sTeam, team);

		sem_info info;
		if (get_sem_info(sCounterSem, &info) == B_OK) {
			context.Print("team %" B_PRId32 " still has its semaphores: no "
				"exec() since it registered, nothing tested\n", team);
			return true;
		}

		const bool isServer = sService->IsServer(team);
		context.Print("team %" B_PRId32 " after exec(): server team %"
			B_PRId32 ", IsServer(): %d\n", team, sService->ServerTeam(),
			(int)isServer);
		TEST_ASSERT_PRINT(!isServer, "team %" B_PRId32 " is still taken for "
			"the server after exec()", team);

		// (the areas of the service stay, as those of the real one would)
		sTeam = -1;
		return true;
	}

private:
	static MessagingService*	sService;
	static sem_id				sLockSem;
	static sem_id				sCounterSem;
	static team_id				sTeam;
};


MessagingService* MessagingServerTest::sService = NULL;
sem_id MessagingServerTest::sLockSem = -1;
sem_id MessagingServerTest::sCounterSem = -1;
team_id MessagingServerTest::sTeam = -1;


TestSuite*
create_messaging_server_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("messaging_server");

	ADD_STANDARD_TEST(suite, MessagingServerTest, Register);
	ADD_STANDARD_TEST(suite, MessagingServerTest, AfterExec);

	return suite;
}


TestSuite*
create_messaging_area_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("messaging_area");

	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandOffsets);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandSizes);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandLists);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestOnlyCommandKept);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestDataSizes);

	return suite;
}

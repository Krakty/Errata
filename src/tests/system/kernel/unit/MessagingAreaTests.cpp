/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "MessagingAreaTests.h"

#include <string.h>

#include <KernelExport.h>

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
		_SetList(-1, kFirstOffset, kFirstOffset);
		TEST_ASSERT(fArea->IsEmpty());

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


TestSuite*
create_messaging_area_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("messaging_area");

	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandOffsets);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandSizes);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestCommandLists);
	ADD_STANDARD_TEST(suite, MessagingAreaTest, TestDataSizes);

	return suite;
}

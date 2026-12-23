/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "UserMemoryTests.h"

#include <string.h>

#include <KernelExport.h>

#include <kernel.h>

#include "Test.h"


/*!	Tests the range check of user_memcpy(), user_memset() and user_strlcpy()
	at the edges of the address space.
*/
class UserMemoryRangeTest : public StandardTestDelegate {
public:
	UserMemoryRangeTest()
	{
	}

	/*!	A range that ends with the last byte of the address space is valid.
		The check used to compute the address after the range, which is 0
		here, and took that for an overflow.
	*/
	bool TestLastPage(TestContext& context)
	{
		const addr_t lastPage = ~(addr_t)0 - (B_PAGE_SIZE - 1);
		if (IS_USER_ADDRESS(lastPage) || lastPage > KERNEL_TOP) {
			context.Print("the last page is not a kernel address here, "
				"not tested\n");
			return true;
		}

		void* address = (void*)lastPage;
		area_id area = create_area("user memory test last page", &address,
			B_EXACT_ADDRESS, B_PAGE_SIZE, B_FULL_LOCK,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (area < 0) {
			// The kernel does not let us have it, or something else is
			// there already (on 32 bit x86 the page tables), and we must
			// not write to that.
			context.Print("no area at the last page (%s), not tested\n",
				strerror(area));
			return true;
		}

		static char sBuffer[B_PAGE_SIZE];
		static char sPattern[B_PAGE_SIZE];
		for (size_t i = 0; i < B_PAGE_SIZE; i++)
			sPattern[i] = 'a' + i % 26;
		sPattern[B_PAGE_SIZE - 1] = '\0';

		status_t setStatus = user_memset(address, 0x5a, B_PAGE_SIZE);
		const bool setDone = ((uint8*)address)[0] == 0x5a
			&& ((uint8*)address)[B_PAGE_SIZE - 1] == 0x5a;

		status_t copyToStatus = user_memcpy(address, sPattern, B_PAGE_SIZE);
		const bool copiedTo = memcmp(address, sPattern, B_PAGE_SIZE) == 0;

		memset(sBuffer, 0, B_PAGE_SIZE);
		status_t copyFromStatus = user_memcpy(sBuffer, address, B_PAGE_SIZE);
		const bool copiedFrom = memcmp(sBuffer, address, B_PAGE_SIZE) == 0;

		memset(address, 0, B_PAGE_SIZE);
		ssize_t length = user_strlcpy((char*)address, sPattern, B_PAGE_SIZE);
		const bool stringCopied
			= memcmp(address, sPattern, B_PAGE_SIZE) == 0;

		// a range that ends one byte before the last one was always valid
		status_t shorterStatus
			= user_memset(address, 0x33, B_PAGE_SIZE - 1);

		delete_area(area);

		TEST_ASSERT_PRINT(shorterStatus == B_OK, "user_memset() up to the "
			"byte before the last one: %s", strerror(shorterStatus));
		TEST_ASSERT_PRINT(setStatus == B_OK && setDone,
			"user_memset() of the last page: %s", strerror(setStatus));
		TEST_ASSERT_PRINT(copyToStatus == B_OK && copiedTo,
			"user_memcpy() to the last page: %s", strerror(copyToStatus));
		TEST_ASSERT_PRINT(copyFromStatus == B_OK && copiedFrom,
			"user_memcpy() from the last page: %s",
			strerror(copyFromStatus));
		TEST_ASSERT_PRINT(length == (ssize_t)B_PAGE_SIZE - 1 && stringCopied,
			"user_strlcpy() to the last page: %" B_PRIdSSIZE, length);
		return true;
	}

	/*!	An empty range is valid wherever it starts. The check used to look
		at the byte before it, which for the first user address is not a
		user address.
	*/
	bool TestEmptyRange(TestContext& context)
	{
		char buffer[4] = { 1, 2, 3, 4 };

		status_t status = user_memcpy(buffer, (void*)USER_BASE, 0);
		TEST_ASSERT_PRINT(status == B_OK,
			"user_memcpy() of 0 bytes from the first user address: %s",
			strerror(status));

		status = user_memset((void*)USER_BASE, 0, 0);
		TEST_ASSERT_PRINT(status == B_OK,
			"user_memset() of 0 bytes at the first user address: %s",
			strerror(status));

		TEST_ASSERT(buffer[0] == 1 && buffer[3] == 4);
		return true;
	}

	/*!	Ranges that wrap around, or that are partly in user and partly in
		kernel memory, are still refused.
	*/
	bool TestInvalidRanges(TestContext& context)
	{
		static char sBuffer[2 * B_PAGE_SIZE];

		const addr_t lastPage = ~(addr_t)0 - (B_PAGE_SIZE - 1);
		status_t status = user_memcpy(sBuffer, (void*)lastPage,
			B_PAGE_SIZE + 1);
		TEST_ASSERT_PRINT(status == B_BAD_ADDRESS,
			"user_memcpy() of a range that wraps around: %s",
			strerror(status));

		status = user_memcpy(sBuffer, (void*)(~(addr_t)0), 2);
		TEST_ASSERT_PRINT(status == B_BAD_ADDRESS,
			"user_memcpy() of the last byte and the first one: %s",
			strerror(status));

		status = user_memcpy(sBuffer, (void*)(USER_TOP - 15), 32);
		TEST_ASSERT_PRINT(status == B_BAD_ADDRESS,
			"user_memcpy() across the end of user memory: %s",
			strerror(status));

		status = user_memcpy((void*)(USER_TOP - 15), sBuffer, 32);
		TEST_ASSERT_PRINT(status == B_BAD_ADDRESS,
			"user_memcpy() to a range across the end of user memory: %s",
			strerror(status));
		return true;
	}
};


TestSuite*
create_user_memory_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("user_memory");

	ADD_STANDARD_TEST(suite, UserMemoryRangeTest, TestLastPage);
	ADD_STANDARD_TEST(suite, UserMemoryRangeTest, TestEmptyRange);
	ADD_STANDARD_TEST(suite, UserMemoryRangeTest, TestInvalidRanges);

	return suite;
}

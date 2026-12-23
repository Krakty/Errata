/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	BTranslatorRoster::AddTranslators() with lists of paths: every path of a
	colon separated list is used with its complete name, a list of which
	nothing could be added is an error, and a path may name a single
	translator instead of a directory.
*/


#include "TranslatorRosterPathsTest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <TranslatorRoster.h>

#include <cppunit/TestCaller.h>
#include <cppunit/TestSuite.h>


static const char* const kFirstTranslator
	= "/system/add-ons/Translators/STXTTranslator";
static const char* const kSecondTranslator
	= "/system/add-ons/Translators/BMPTranslator";


static int32
count_translators(BTranslatorRoster& roster)
{
	int32 count = -1;
	translator_id* translators = NULL;
	if (roster.GetAllTranslators(&translators, &count) != B_OK)
		return -1;
	delete[] translators;
	return count;
}


/*!	Overwrites the stack below the caller, so that a variable a callee does
	not initialize is not zero by accident.
*/
static void __attribute__((noinline))
fill_stack()
{
	volatile char fill[8192];
	memset((void*)fill, 0x5a, sizeof(fill));
}


TranslatorRosterPathsTest::TranslatorRosterPathsTest(std::string name)
	:
	BTestCase(name)
{
}


CppUnit::Test*
TranslatorRosterPathsTest::Suite()
{
	CppUnit::TestSuite* suite = new CppUnit::TestSuite("TranslatorRosterPaths");

	suite->addTest(new CppUnit::TestCaller<TranslatorRosterPathsTest>(
		"TranslatorRosterPathsTest::PathList Test",
		&TranslatorRosterPathsTest::PathListTest));
	suite->addTest(new CppUnit::TestCaller<TranslatorRosterPathsTest>(
		"TranslatorRosterPathsTest::MissingPaths Test",
		&TranslatorRosterPathsTest::MissingPathsTest));
	suite->addTest(new CppUnit::TestCaller<TranslatorRosterPathsTest>(
		"TranslatorRosterPathsTest::FilePath Test",
		&TranslatorRosterPathsTest::FilePathTest));

	return suite;
}


void
TranslatorRosterPathsTest::setUp()
{
	BTestCase::setUp();

	// two directories with one translator each
	snprintf(fBase, sizeof(fBase), "/tmp/TranslatorRosterPathsTest.%d",
		(int)getpid());
	snprintf(fFirst, sizeof(fFirst), "%s/a", fBase);
	snprintf(fSecond, sizeof(fSecond), "%s/b", fBase);

	char command[1024];
	snprintf(command, sizeof(command), "rm -rf %s && mkdir -p %s %s"
		" && cp %s %s/ && cp %s %s/", fBase, fFirst, fSecond,
		kFirstTranslator, fFirst, kSecondTranslator, fSecond);
	CPPUNIT_ASSERT(system(command) == 0);
}


void
TranslatorRosterPathsTest::tearDown()
{
	char command[512];
	snprintf(command, sizeof(command), "rm -rf %s", fBase);
	system(command);

	BTestCase::tearDown();
}


void
TranslatorRosterPathsTest::PathListTest()
{
	char paths[1024];

	// Every directory of the list is used, with its complete name: the
	// names do not end with a slash here.
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s:%s", fFirst, fSecond);
		BTranslatorRoster roster;
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(paths));
		CPPUNIT_ASSERT_EQUAL((int32)2, count_translators(roster));
	}

	// the same with slashes
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s/:%s/", fFirst, fSecond);
		BTranslatorRoster roster;
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(paths));
		CPPUNIT_ASSERT_EQUAL((int32)2, count_translators(roster));
	}

	// a single directory
	NextSubTest();
	{
		BTranslatorRoster roster;
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(fSecond));
		CPPUNIT_ASSERT_EQUAL((int32)1, count_translators(roster));
	}
}


void
TranslatorRosterPathsTest::MissingPathsTest()
{
	char paths[1024];

	// directories that do not exist beside one that does: its translator
	// is added, and that is a success
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s/none:%s:%s/none", fBase, fFirst,
			fBase);
		BTranslatorRoster roster;
		fill_stack();
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(paths));
		CPPUNIT_ASSERT_EQUAL((int32)1, count_translators(roster));
	}

	// nothing of the list exists: an error
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s/none1:%s/none2", fBase, fBase);
		BTranslatorRoster roster;
		fill_stack();
		CPPUNIT_ASSERT(roster.AddTranslators(paths) != B_OK);
		CPPUNIT_ASSERT_EQUAL((int32)0, count_translators(roster));
	}

	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s/none1", fBase);
		BTranslatorRoster roster;
		fill_stack();
		CPPUNIT_ASSERT(roster.AddTranslators(paths) != B_OK);
	}
}


void
TranslatorRosterPathsTest::FilePathTest()
{
	char paths[1024];

	// a path may name one translator
	NextSubTest();
	{
		BTranslatorRoster roster;
		fill_stack();
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(kFirstTranslator));
		CPPUNIT_ASSERT_EQUAL((int32)1, count_translators(roster));
	}

	// ... also in a list, beside a directory
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s:%s", kFirstTranslator, fSecond);
		BTranslatorRoster roster;
		CPPUNIT_ASSERT_EQUAL(B_OK, roster.AddTranslators(paths));
		CPPUNIT_ASSERT_EQUAL((int32)2, count_translators(roster));
	}

	// a file that is no translator is an error
	NextSubTest();
	{
		snprintf(paths, sizeof(paths), "%s/text", fBase);
		char command[1024];
		snprintf(command, sizeof(command), "echo text > %s", paths);
		CPPUNIT_ASSERT(system(command) == 0);

		BTranslatorRoster roster;
		fill_stack();
		CPPUNIT_ASSERT(roster.AddTranslators(paths) != B_OK);
		CPPUNIT_ASSERT_EQUAL((int32)0, count_translators(roster));
	}
}

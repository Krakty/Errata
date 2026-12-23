/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef TRANSLATOR_ROSTER_PATHS_TEST_H
#define TRANSLATOR_ROSTER_PATHS_TEST_H


#include <TestCase.h>
#include <TestSuite.h>


class TranslatorRosterPathsTest : public BTestCase {
public:
								TranslatorRosterPathsTest(
									std::string name = "");

	static	CppUnit::Test*		Suite();

			void				PathListTest();
			void				MissingPathsTest();
			void				FilePathTest();

	virtual	void				setUp();
	virtual	void				tearDown();

private:
			char				fBase[256];
			char				fFirst[280];
			char				fSecond[280];
};


#endif	// TRANSLATOR_ROSTER_PATHS_TEST_H

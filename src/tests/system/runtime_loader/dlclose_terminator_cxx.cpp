/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * A C++ library for test_dlclose_terminators.sh: a global with a destructor
 * that frees memory through libstdc++, loaded and unloaded by a C program
 * that does not itself need libstdc++.
 */

#include <string>


static std::string sString(100, 'x');


extern "C" int
dlclose_cxx_length(void)
{
	return (int)sString.size();
}

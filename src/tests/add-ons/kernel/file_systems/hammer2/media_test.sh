#!/bin/sh
# SPDX-License-Identifier: MIT
# Run with a new scratch directory as the only argument.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
engine=$src/../../../../../add-ons/kernel/file_systems/hammer2
mkdir "$1"
cd "$1"
export TMPDIR=$PWD
cc -O2 -c "$engine/xxhash.c" "$engine/hammer2_lz4.c"
c++ -std=c++11 -O2 -I"$engine" "$src/media_test.cpp" "$engine/Volume.cpp" \
	xxhash.o hammer2_lz4.o -lz -o media_test
./media_test media.img

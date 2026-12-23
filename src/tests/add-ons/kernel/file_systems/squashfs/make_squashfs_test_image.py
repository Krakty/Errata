#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Writes a minimal SquashFS 4.0 image for squashfs_low_memory_read_test.sh on
# a host without mksquashfs. Everything is stored uncompressed, which the
# format allows per block. Contents: /big.bin of 394216 bytes in four blocks
# of 128 KiB: data, a sparse block, data, and a short last block of 1000
# bytes (no fragment).
#
# Usage: make_squashfs_test_image.py <image> ; prints the sha256 of big.bin.
# squashfs_low_memory_read_test.sh has the same checksum.
import hashlib, struct, sys

BS = 131072
NOW = 1797500000

def meta(data):
	assert len(data) <= 8192
	return struct.pack('<H', len(data) | 0x8000) + data

b0 = bytes((i * 7 + 3) & 0xff for i in range(BS))
b2 = bytes((i * 13 + 5) & 0xff for i in range(BS))
b3 = bytes((i * 31 + 1) & 0xff for i in range(1000))
content = b0 + bytes(BS) + b2 + b3

out = bytearray(96)
data_start = len(out)
out += b0 + b2 + b3

# inode table: the file (inode 2), then the root directory (inode 1)
file_inode = struct.pack('<HHHHII', 2, 0o644, 0, 0, NOW, 2)
file_inode += struct.pack('<IIII', data_start, 0xffffffff, 0, len(content))
file_inode += struct.pack('<IIII', BS | 1 << 24, 0, BS | 1 << 24,
	len(b3) | 1 << 24)
name = b'big.bin'
listing = struct.pack('<III', 0, 0, 2)
listing += struct.pack('<HhHH', 0, 0, 2, len(name) - 1) + name
root_offset = len(file_inode)
root_inode = struct.pack('<HHHHII', 1, 0o755, 0, 0, NOW, 1)
root_inode += struct.pack('<IIHHI', 0, 2, len(listing) + 3, 0, 2)

inode_table = len(out)
out += meta(file_inode + root_inode)
directory_table = len(out)
out += meta(listing)
fragment_table = len(out)
id_block = len(out)
out += meta(struct.pack('<I', 0))
id_table = len(out)
out += struct.pack('<Q', id_block)
bytes_used = len(out)

NONE = 0xffffffffffffffff
out[0:96] = struct.pack('<IIIIIHHHHHHQQQQQQQQ', 0x73717368, 2, NOW, BS, 0,
	1, 17, 0x0002 | 0x0008 | 0x0010 | 0x0200, 1, 4, 0, root_offset, bytes_used,
	id_table, NONE, inode_table, directory_table, fragment_table, NONE)
out += bytes(-len(out) % 4096)
open(sys.argv[1], 'wb').write(out)
print(hashlib.sha256(content).hexdigest(), 'big.bin', len(content))

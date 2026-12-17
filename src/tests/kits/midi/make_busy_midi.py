#!/usr/bin/env python3
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""Writes a standard MIDI file that keeps the soft synth busy: ten channels
with different programs and a dense run of notes for about a minute.

make_busy_midi.py OUT.mid
"""
import struct
import sys


def vlq(n):
	out = [n & 0x7f]
	n >>= 7
	while n:
		out.insert(0, (n & 0x7f) | 0x80)
		n >>= 7
	return bytes(out)


def main():
	events = vlq(0) + b"\xff\x51\x03" + struct.pack(">I", 500000)[1:]
	for channel in range(10):
		events += vlq(0) + bytes([0xc0 | channel, (channel * 11) % 128])
	for i in range(4000):
		channel = i % 10
		events += vlq(0 if i % 10 else 24) \
			+ bytes([0x90 | channel, 36 + (i * 7) % 48, 100])
		events += vlq(0) + bytes([0x80 | ((i + 5) % 10),
			36 + ((i + 5) * 7) % 48, 0])
	events += vlq(0) + b"\xff\x2f\x00"
	track = b"MTrk" + struct.pack(">I", len(events)) + events
	with open(sys.argv[1], "wb") as f:
		f.write(b"MThd" + struct.pack(">IHHH", 6, 0, 1, 96) + track)


if __name__ == "__main__":
	main()

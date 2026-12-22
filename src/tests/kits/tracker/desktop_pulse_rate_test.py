#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19822: the Desktop window pulsed every 20 ms forever after a
# rubber band selection (or every 100 ms after a drag) on the Desktop, so a
# replicant there (AboutSystem) refreshed far faster than the 0.5 s it asks
# for, and Tracker's Desktop thread kept waking up.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen. It draws a rubber band on an empty part of the Desktop, waits, and
# then measures the CPU time of Tracker's "w>Desktop" thread (ps -a) over
# 20 seconds of idling. With the normal 0.5 s pulse it stays at a few ms.
#
# Usage: desktop_pulse_rate_test.py <QMP socket> <ssh command...>
import json
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
IDLE = 20
LIMIT_MS = 30

qmpPath = sys.argv[1]
ssh = sys.argv[2:]

sock = socket.socket(socket.AF_UNIX)
sock.connect(qmpPath)
qmp = sock.makefile("rw")
qmp.readline()


def command(name, **arguments):
	qmp.write(json.dumps({"execute": name, "arguments": arguments}) + "\n")
	qmp.flush()
	while True:
		reply = json.loads(qmp.readline())
		if "return" in reply or "error" in reply:
			return reply


def move(x, y):
	command("input-send-event", events=[
		{"type": "abs", "data": {"axis": "x",
			"value": round(x * 32767 / (WIDTH - 1))}},
		{"type": "abs", "data": {"axis": "y",
			"value": round(y * 32767 / (HEIGHT - 1))}}])


def button(down):
	command("input-send-event", events=[
		{"type": "btn", "data": {"button": "left", "down": down}}])


def desktop_thread_time():
	out = subprocess.run(ssh + ["ps -a | grep '^w>Desktop '"],
		capture_output=True, text=True).stdout.split()
	# name, id, state, priority, user time, kernel time (ms)
	return int(out[4]) + int(out[5])


command("qmp_capabilities")

# rubber band selection on an empty part of the Desktop
move(300, 300)
time.sleep(0.3)
button(True)
time.sleep(0.3)
for step in range(1, 11):
	move(300 + 20 * step, 300 + 20 * step)
	time.sleep(0.05)
time.sleep(0.3)
button(False)
time.sleep(2)

start = desktop_thread_time()
time.sleep(IDLE)
used = desktop_thread_time() - start
print("w>Desktop used %d ms of CPU in %d s after a rubber band selection"
	% (used, IDLE))
if used <= LIMIT_MS:
	print("PASS: the Desktop window is back to its normal pulse rate")
	sys.exit(0)
print("FAIL: the Desktop window keeps pulsing fast")
sys.exit(1)

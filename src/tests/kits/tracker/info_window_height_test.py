#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19433: the Get Info window could only be made wider, not
# taller, also when its Attributes tab had more rows than it could show.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen. It gives a file 30 attributes, opens its Get Info window from a
# list view window (Command-I), switches to the Attributes tab, drags the
# window's resize corner 300 pixels down and reads the window frame with hey.
#
# Usage: info_window_height_test.py <QMP socket> <ssh command...>
import json
import re
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
FILE_POSE = (360, 347)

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


def click(x, y):
	move(x, y)
	time.sleep(0.3)
	button(True)
	time.sleep(0.08)
	button(False)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=30).stdout


def frame():
	out = guest("hey Tracker get Frame of Window 'many info'")
	m = re.search(r"BRect\(([-\d.]+), ([-\d.]+), ([-\d.]+), ([-\d.]+)\)", out)
	return tuple(float(v) for v in m.groups()) if m else None


command("qmp_capabilities")
guest("rm -rf ~/iw; mkdir ~/iw; echo 1 > ~/iw/many"
	"; for i in $(seq 1 30); do"
	" addattr -t string attribute_with_a_long_name_$i \"value $i\" ~/iw/many"
	"; done"
	"; open ~/iw; sleep 2"
	"; hey Tracker set Frame of Window iw to 'BRect(300,300,800,600)'"
	" > /dev/null; sleep 1")

click(*FILE_POSE)
time.sleep(0.3)
command("send-key", keys=[{"type": "qcode", "data": "alt"},
	{"type": "qcode", "data": "i"}])
time.sleep(2)
guest("hey Tracker set Frame of Window 'many info' to"
	" 'BRect(70,50,542,286)' > /dev/null")
time.sleep(0.5)
before = frame()
# the Attributes tab
click(300, 108)
time.sleep(0.8)

# drag the resize corner down
corner = (before[2] + 3, before[3] + 3)
move(*corner)
time.sleep(0.3)
button(True)
time.sleep(0.3)
for i in range(1, 21):
	move(corner[0], corner[1] + 15 * i)
	time.sleep(0.03)
time.sleep(0.3)
button(False)
time.sleep(0.8)
after = frame()

guest("hey Tracker quit Window 'many info' > /dev/null 2>&1"
	"; hey Tracker quit Window iw > /dev/null 2>&1; rm -rf ~/iw")
print("info window frame before:", before, "after dragging the corner"
	" 300 px down:", after)
if after is None or before is None:
	print("FAIL: no info window")
	sys.exit(2)
if after[3] - before[3] >= 100:
	print("PASS: the info window grew in height")
	sys.exit(0)
print("FAIL: the info window kept its height")
sys.exit(1)

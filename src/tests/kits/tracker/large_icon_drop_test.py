#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19698: a file dragged from a folder shown with large icons
# to the Desktop (32 x 32 icons) was not placed under the mouse: the offset
# between the grabbed point and the icon's corner was kept in the source's
# icon size.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen. It opens a folder with one file, switches it to 64 x 64 icons
# through its Window menu, grabs the icon near its lower right corner, drops
# it on the Desktop and reads the new pose location: the drop point must lie
# inside the dropped 32 x 32 icon.
#
# Usage: large_icon_drop_test.py <QMP socket> <ssh command...>
import json
import socket
import struct
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
WINDOW = "BRect(300,300,800,600)"
WINDOW_MENU = (365, 310)
ICON_VIEW_ITEM = (390, 332)
SIZE_64_ITEM = (600, 393)
# The first icon of the folder spans about (340, 365) - (404, 429) at 64 x 64.
GRAB = (392, 412)
DROP = (1000, 200)
ICON = 32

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


def click(point):
	move(*point)
	time.sleep(0.3)
	button(True)
	time.sleep(0.08)
	button(False)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=30).stdout


command("qmp_capabilities")
guest("rm -rf ~/ld ~/Desktop/dropme; mkdir ~/ld; echo 1 > ~/ld/dropme"
	"; open ~/ld; sleep 2"
	"; hey Tracker set Frame of Window ld to '%s' > /dev/null; sleep 1"
	% WINDOW)

click(WINDOW_MENU)
time.sleep(0.6)
move(*ICON_VIEW_ITEM)
time.sleep(0.8)
move(SIZE_64_ITEM[0], ICON_VIEW_ITEM[1])
time.sleep(0.2)
click(SIZE_64_ITEM)
time.sleep(1.5)

move(*GRAB)
time.sleep(0.3)
button(True)
time.sleep(0.3)
for i in range(1, 26):
	move(GRAB[0] + (DROP[0] - GRAB[0]) * i / 25,
		GRAB[1] + (DROP[1] - GRAB[1]) * i / 25)
	time.sleep(0.03)
time.sleep(0.5)
button(False)
time.sleep(1.5)

data = guest("catattr -r _trk/pinfo_le ~/Desktop/dropme 2>/dev/null"
	" | od -An -tx1 -v")
raw = bytes(int(x, 16) for x in data.split())
guest("hey Tracker quit Window ld > /dev/null 2>&1"
	"; rm -rf ~/ld ~/Desktop/dropme")
if len(raw) < 24:
	print("FAIL: the file was not dropped on the Desktop")
	sys.exit(2)
x, y = struct.unpack_from("<ff", raw, 16)
print("grabbed at (%d, %d) in 64 x 64 icon view, dropped at (%d, %d),"
	" new icon at (%g, %g)" % (GRAB + DROP + (x, y)))
if x <= DROP[0] < x + ICON and y <= DROP[1] < y + ICON:
	print("PASS: the dropped icon is under the mouse")
	sys.exit(0)
print("FAIL: the dropped icon is not under the mouse")
sys.exit(1)

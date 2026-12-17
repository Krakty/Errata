#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #20363: a folder created from the Desktop context menu near
# the bottom of the screen was placed where the menu window was moved to,
# not where the user clicked.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen. It right-clicks the Desktop near the bottom of the screen, picks
# New > New folder (the menu is moved up so that its bottom is the screen's)
# and reads the new folder's pose location attribute through ssh.
#
# Usage: new_folder_at_click_test.py <QMP socket> <ssh command...>
import json
import socket
import struct
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
CLICK = (640, 790)
# The window context menu is 266 pixels high; "New" is its second item.
NEW_ITEM = (CLICK[0] + 60, HEIGHT - 225)
# "New folder" is the first item of the submenu to its right.
NEW_FOLDER_ITEM = (CLICK[0] + 240, HEIGHT - 224)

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
	time.sleep(0.2)


def button(name, down):
	command("input-send-event", events=[
		{"type": "btn", "data": {"button": name, "down": down}}])
	time.sleep(0.1)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True).stdout


command("qmp_capabilities")
guest("rm -rf ~/Desktop/'New folder'")

move(*CLICK)
button("right", True)
button("right", False)
time.sleep(0.8)
move(*NEW_ITEM)
time.sleep(0.8)
move(*NEW_FOLDER_ITEM)
button("left", True)
button("left", False)
time.sleep(1)
# leave the name edit
command("send-key", keys=[{"type": "qcode", "data": "ret"}])
time.sleep(0.5)

data = guest("catattr -r _trk/pinfo_le ~/Desktop/'New folder' 2>/dev/null"
	" | od -An -tx1 -v")
raw = bytes(int(x, 16) for x in data.split())
guest("rm -rf ~/Desktop/'New folder'")
if len(raw) < 24:
	print("FAIL: no 'New folder' with a pose location on the Desktop")
	sys.exit(1)
# PoseInfo: bool invisible, ino_t parent (8, aligned), BPoint location
x, y = struct.unpack_from("<ff", raw, 16)
print("clicked at (%d, %d), new folder at (%g, %g)" % (CLICK + (x, y)))
if abs(x - CLICK[0]) <= 2 and abs(y - CLICK[1]) <= 2:
	print("PASS: the new folder is where the menu was opened")
	sys.exit(0)
print("FAIL: the new folder is not at the click point")
sys.exit(1)

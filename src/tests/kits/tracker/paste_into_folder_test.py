#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #19774: "Paste" in the context menu of a folder pasted into
# the folder of the window, not into the folder that was clicked.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen. It opens ~/A (one file "a") and ~/B (one folder "C") in list view,
# cuts "a" with Command-X, right-clicks "C", picks "Paste" and looks where
# "a" went.
#
# Usage: paste_into_folder_test.py <QMP socket> <ssh command...>
import json
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
FILE_A = (143, 347)
FOLDER_C = (644, 347)
# "Paste" is the 15th line of the pose context menu opened at FOLDER_C
PASTE_ITEM = (675, 630)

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


def click(point, button="left"):
	command("input-send-event", events=[
		{"type": "abs", "data": {"axis": "x",
			"value": round(point[0] * 32767 / (WIDTH - 1))}},
		{"type": "abs", "data": {"axis": "y",
			"value": round(point[1] * 32767 / (HEIGHT - 1))}}])
	time.sleep(0.3)
	for down in (True, False):
		command("input-send-event", events=[
			{"type": "btn", "data": {"button": button, "down": down}}])
		time.sleep(0.08)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=30).stdout


command("qmp_capabilities")
guest("rm -rf ~/A ~/B; mkdir -p ~/A ~/B/C; echo a > ~/A/a"
	"; open ~/A; sleep 2"
	"; hey Tracker set Frame of Window A to 'BRect(100,300,500,600)' > /dev/null"
	"; open ~/B; sleep 2"
	"; hey Tracker set Frame of Window B to 'BRect(600,300,1000,600)' > /dev/null"
	"; sleep 1")

click(FILE_A)
time.sleep(0.3)
command("send-key", keys=[{"type": "qcode", "data": "alt"},
	{"type": "qcode", "data": "x"}])
time.sleep(0.5)
click(FOLDER_C, "right")
time.sleep(0.8)
click(PASTE_ITEM)
time.sleep(2)

where = guest("cd ~ && ls -d A/a B/a B/C/a 2>/dev/null").split()
guest("hey Tracker quit Window A > /dev/null 2>&1"
	"; hey Tracker quit Window B > /dev/null 2>&1; rm -rf ~/A ~/B")
print("after Paste in the context menu of B/C, the file is at:", where)
if where == ["B/C/a"]:
	print("PASS: pasted into the clicked folder")
	sys.exit(0)
print("FAIL: not pasted into the clicked folder")
sys.exit(1)

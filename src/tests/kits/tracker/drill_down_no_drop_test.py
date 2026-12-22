#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #8934: when a dragged file was held over a folder until its
# drill-down menu opened, moving the mouse over a menu item and then out of
# the menu, with the button still down, dropped the file on that item.
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen with the default Desktop icons ("home" at (146, 38)). It opens a
# folder with one file, drags the file onto the Desktop's home icon, waits
# for the drill-down menu, moves over its first item (the folder
# "aa_target", whose own submenu opens), leaves the menu and, with the
# button still held, checks whether the file was moved there. The drag then
# ends on its own window.
#
# Usage: drill_down_no_drop_test.py <QMP socket> <ssh command...>
import json
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
HOME_ICON = (146, 38)
FIRST_ITEM = (220, 48)
OUTSIDE = (900, 450)
FILE_POSE = (352, 347)
WINDOW = "BRect(300,300,800,600)"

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


def glide(start, end, steps=20):
	for i in range(1, steps + 1):
		move(start[0] + (end[0] - start[0]) * i / steps,
			start[1] + (end[1] - start[1]) * i / steps)
		time.sleep(0.03)


def button(down):
	command("input-send-event", events=[
		{"type": "btn", "data": {"button": "left", "down": down}}])


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=30).stdout


command("qmp_capabilities")
guest("rm -rf ~/dd ~/aa_target; mkdir -p ~/dd ~/aa_target/sub; echo 1 > ~/dd/dragme"
	"; open ~/dd; sleep 2"
	"; hey Tracker set Frame of Window dd to '%s' > /dev/null; sleep 1"
	% WINDOW)

move(*FILE_POSE)
time.sleep(0.3)
button(True)
time.sleep(0.3)
glide(FILE_POSE, HOME_ICON)
move(HOME_ICON[0] + 1, HOME_ICON[1] + 1)
move(*HOME_ICON)
time.sleep(2.5)
glide(HOME_ICON, FIRST_ITEM, 5)
time.sleep(1)
move(*OUTSIDE)
time.sleep(2)

moved = [name for name in guest("ls ~/aa_target").split() if name != "sub"]
# end the drag on the source window, where it does nothing
glide(OUTSIDE, (600, 500), 5)
time.sleep(0.3)
button(False)
time.sleep(1)
# dismiss an alert, if one came up
command("send-key", keys=[{"type": "qcode", "data": "esc"}])
time.sleep(0.5)
guest("hey Tracker quit Window dd > /dev/null 2>&1; rm -rf ~/dd ~/aa_target")

print("files in aa_target while the button was still down:", moved)
if moved:
	print("FAIL: leaving the drill-down menu dropped the file")
	sys.exit(1)
print("PASS: nothing was dropped while dragging")
sys.exit(0)

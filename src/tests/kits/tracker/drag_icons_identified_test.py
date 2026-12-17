#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #8542: dragging files that had no file type yet showed the
# generic file icon in the drag image, although Tracker identifies the
# files when the drag starts and shows their real icons in the window
# afterwards.
#
# This test runs on the host of a QEMU guest with a USB tablet and a QMP
# socket, on a 1280x800 screen with the default Desktop color (51,102,152).
# It creates twelve ZIP files without a BEOS:TYPE attribute, opens their
# folder (list view), selects them all and drags them over the Desktop. A
# screen dump taken during the drag shows the icon of the first file: the
# generic file icon is blue, the ZIP icon is grey and green.
#
# Usage: drag_icons_identified_test.py <QMP socket> <scratch dir>
#	<ssh command...>
import json
import os
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
DESKTOP = (51, 102, 152)
FIRST_POSE = (160, 148)
DRAG_TO = (820, 470)
# where the first icon of the drag image is, relative to DRAG_TO
ICON = (DRAG_TO[0] - 39, DRAG_TO[1] - 7, 18, 16)

qmpPath = sys.argv[1]
scratch = sys.argv[2]
ssh = sys.argv[3:]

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


def key(*keys):
	command("send-key", keys=[{"type": "qcode", "data": k} for k in keys])


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=60).stdout


command("qmp_capabilities")
guest("rm -rf ~/drag_icons_test; mkdir ~/drag_icons_test; cd ~/drag_icons_test"
	"; for i in $(seq 1 12); do echo x > file$i.zip; done"
	"; for f in *; do rmattr BEOS:TYPE $f 2> /dev/null; done"
	"; open ~/drag_icons_test; sleep 2"
	"; hey Tracker set Frame of Window drag_icons_test"
	" to 'BRect(100,100,600,500)' > /dev/null; sleep 1")

# activate the window, list view, select all
move(350, 450)
time.sleep(0.2)
button(True)
button(False)
time.sleep(0.3)
key("alt", "3")
time.sleep(0.5)
key("alt", "a")
time.sleep(0.5)

x, y = FIRST_POSE
move(x, y)
time.sleep(0.2)
button(True)
time.sleep(0.3)
for step in range(1, 16):
	move(x + (DRAG_TO[0] - 20 - x) * step / 15,
		y + (DRAG_TO[1] - 20 - y) * step / 15)
	time.sleep(0.03)
time.sleep(1)
move(*DRAG_TO)
time.sleep(1)
ppm = os.path.join(scratch, "drag_icons.ppm")
command("screendump", filename=ppm)
time.sleep(0.5)
key("esc")
move(300, 300)
button(False)
time.sleep(1)
guest("hey Tracker quit Window drag_icons_test > /dev/null 2>&1"
	"; rm -rf ~/drag_icons_test")

with open(ppm, "rb") as f:
	data = f.read()
header = data.split(b"\n", 3)
width = int(header[1].split()[0])
pixels = header[3]
left, top, w, h = ICON
iconPixels = 0
bluePixels = 0
for row in range(top, top + h):
	for column in range(left, left + w):
		offset = (row * width + column) * 3
		r, g, b = pixels[offset:offset + 3]
		if abs(r - DESKTOP[0]) + abs(g - DESKTOP[1]) + abs(b - DESKTOP[2]) < 20:
			continue
		iconPixels += 1
		if b > g + 25:
			bluePixels += 1

print("drag image icon: %d pixels, %d of them blue" % (iconPixels, bluePixels))
if iconPixels < 50:
	print("FAIL: no drag image found")
	sys.exit(1)
if bluePixels > iconPixels / 2:
	print("FAIL: the drag image shows the generic file icon")
	sys.exit(1)
print("PASS: the drag image shows the ZIP icon")
sys.exit(0)

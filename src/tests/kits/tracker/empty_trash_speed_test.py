#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #14917: while emptying the Trash, the status window showed
# its item counts as sizes ("9.66 KiB of 19.53 KiB, 4.74 KiB/s" for 20000
# files).
#
# This test runs on the host of a QEMU guest with a USB tablet
# (-device qemu-xhci -device usb-tablet) and a QMP socket, on a 1280x800
# screen with the default Desktop icons. It puts 40000 empty files in the
# Trash, picks "Empty Trash" from the Trash icon's context menu, takes
# screen dumps while Tracker deletes them and reads the status window with
# tesseract (host tool, Apache-2.0, not linked; only its Latin "afr" data
# is needed).
#
# Usage: empty_trash_speed_test.py <QMP socket> <scratch dir> <ssh command...>
import json
import os
import re
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
TRASH_ICON = (545, 38)
EMPTY_TRASH_ITEM = (595, 79)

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


def click(x, y, button="left"):
	command("input-send-event", events=[
		{"type": "abs", "data": {"axis": "x",
			"value": round(x * 32767 / (WIDTH - 1))}},
		{"type": "abs", "data": {"axis": "y",
			"value": round(y * 32767 / (HEIGHT - 1))}}])
	time.sleep(0.2)
	for down in (True, False):
		command("input-send-event", events=[
			{"type": "btn", "data": {"button": button, "down": down}}])
		time.sleep(0.08)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True).stdout


command("qmp_capabilities")
guest("mkdir -p /boot/trash/many && cd /boot/trash/many"
	" && for i in $(seq 1 40000); do : > f$i; done")

click(*TRASH_ICON, "right")
time.sleep(0.8)
click(*EMPTY_TRASH_ITEM)

texts = []
for shot in range(12):
	time.sleep(0.7)
	ppm = os.path.join(scratch, "trash%d.ppm" % shot)
	png = os.path.join(scratch, "trash%d.png" % shot)
	command("screendump", filename=ppm)
	time.sleep(0.3)
	# the status window opens near the top left of the screen
	subprocess.run(["magick", ppm, "-crop", "640x320+100+100", "+repage",
		"-colorspace", "gray", "-resize", "400%", png], check=True)
	text = subprocess.run(["tesseract", png, "-", "-l", "afr"],
		capture_output=True,
		text=True).stdout
	lines = [line for line in text.splitlines()
		if re.search(r"/s\b|of \d", line)]
	texts += lines
	if any("/s" in line for line in lines):
		break

for i in range(30):
	if guest("ls /boot/trash | wc -l").strip() == "0":
		break
	time.sleep(1)

print("status window text:", texts)
speed = [line for line in texts if "/s" in line]
if not speed:
	print("FAIL: no speed shown (the deletion was too fast to see?)")
	sys.exit(2)
if any(re.search(r"[KMG]i?B|\bbytes?\b", line) for line in speed):
	print("FAIL: item counts are shown as sizes")
	sys.exit(1)
if any(re.search(r"tems/s", line) for line in speed):
	print("PASS: the speed is shown in items per second")
	sys.exit(0)
print("FAIL: unexpected status text")
sys.exit(1)

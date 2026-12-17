#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #12859: the "Mark as Read" and "Mark as…" Tracker add-ons
# (and "Label as…") were offered as applications in "Open with…" for an
# e-mail file. They declare the types they handle, but they are not
# applications: opening the file with them fails.
#
# This test runs on the host of a QEMU guest with a USB tablet and a QMP
# socket, on a 1280x800 screen. It creates an e-mail file, opens its
# folder, selects the file, presses Control-Command-O for the "Open with"
# window and lists the candidates with hey. Mail must be among them and
# none of the add-ons above.
#
# Usage: open_with_addons_test.py <QMP socket> <ssh command...>
import json
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
FILE_POSE = (355, 348)
ADD_ONS = ("Mark as Read", "Mark as…", "Label as…")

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


def click(x, y):
	command("input-send-event", events=[
		{"type": "abs", "data": {"axis": "x",
			"value": round(x * 32767 / (WIDTH - 1))}},
		{"type": "abs", "data": {"axis": "y",
			"value": round(y * 32767 / (HEIGHT - 1))}}])
	time.sleep(0.2)
	for down in (True, False):
		command("input-send-event", events=[
			{"type": "btn", "data": {"button": "left", "down": down}}])
		time.sleep(0.06)


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=60).stdout


command("qmp_capabilities")
guest("rm -rf ~/open_with_test; mkdir ~/open_with_test"
	"; printf 'From: a@b\\nSubject: x\\n\\nhi\\n' > ~/open_with_test/mail"
	"; addattr -t mime BEOS:TYPE text/x-email ~/open_with_test/mail"
	"; open ~/open_with_test; sleep 2"
	"; hey Tracker set Frame of Window open_with_test"
	" to 'BRect(300,300,800,600)' > /dev/null; sleep 1")
click(*FILE_POSE)
time.sleep(0.3)
command("send-key", keys=[{"type": "qcode", "data": key}
	for key in ("ctrl", "alt", "o")])
time.sleep(4)
output = guest("hey Tracker get Entry of Poses of Window 'Open mail with:'")
guest("hey Tracker quit Window 'Open mail with:' > /dev/null 2>&1"
	"; hey Tracker quit Window open_with_test > /dev/null 2>&1"
	"; rm -rf ~/open_with_test")

candidates = [line.split(" : ", 1)[1] for line in output.splitlines()
	if "B_REF_TYPE" in line]
print("Open with candidates:")
for candidate in candidates:
	print("  " + candidate)
offered = [path for path in candidates
	if path.rsplit("/", 1)[-1] in ADD_ONS]
if not any(path.endswith("/Mail") for path in candidates):
	print("FAIL: the Open with window did not list Mail")
	sys.exit(1)
if offered:
	print("FAIL: add-ons offered as applications:", ", ".join(offered))
	sys.exit(1)
print("PASS")
sys.exit(0)

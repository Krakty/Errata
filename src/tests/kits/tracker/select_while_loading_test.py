#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #16643: "Open Target Folder" (and anything else that opens a
# folder and sends Tracker a 'Tsel' message) did not show the file asked for
# when the folder was large. The selection was made while the folder was
# still being read: the file had no pose yet and nothing was selected, or
# the list was sorted again afterwards and the file was out of view.
#
# This test runs on the host of a QEMU guest with a QMP socket. Like the
# Open Target Folder add-on, it opens a folder of 3000 files in list view
# and sends 'Tsel' at once. It then checks with hey that the file is
# selected, and on a screen dump that it is in view: a selected name in
# list view is drawn on a black background.
#
# Usage: select_while_loading_test.py <QMP socket> <scratch dir>
#	<ssh command...>
import json
import os
import re
import socket
import subprocess
import sys
import time

qmpPath = sys.argv[1]
scratch = sys.argv[2]
ssh = sys.argv[3:]

DIR = "/boot/home/select_while_loading_test"
TITLE = "select_while_loading_test"
NAME = "f2500"


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=120).stdout


guest("rm -rf %s; mkdir %s; cd %s; for i in $(seq 1001 4000);"
	" do : > f${i#1}; done" % (DIR, DIR, DIR))
output = guest("open %s; hey Tracker Tsel with refs='file(%s/%s)' > /dev/null"
	"; sleep 6"
	"; hey Tracker get Selection of Poses of Window %s 2>&1"
	"; hey Tracker get Frame of Window %s" % (DIR, DIR, NAME, TITLE, TITLE))
selected = re.findall(r'"result" \(B_REF_TYPE\) : (.*)', output)
frame = [float(v) for v in re.search(
	r"BRect\(([-\d.]+), ([-\d.]+), ([-\d.]+), ([-\d.]+)\)", output).groups()]

sock = socket.socket(socket.AF_UNIX)
sock.connect(qmpPath)
qmp = sock.makefile("rw")
qmp.readline()
for command in ({"execute": "qmp_capabilities"}, {"execute": "screendump",
		"arguments": {"filename": os.path.join(scratch, "select.ppm")}}):
	qmp.write(json.dumps(command) + "\n")
	qmp.flush()
	while "return" not in json.loads(qmp.readline()):
		pass
time.sleep(0.5)
guest("hey Tracker quit Window %s > /dev/null 2>&1; rm -rf %s" % (TITLE, DIR))

# look for a run of black pixels in the Name column, inside the window
with open(os.path.join(scratch, "select.ppm"), "rb") as f:
	data = f.read()
header = data.split(b"\n", 3)
width, height = map(int, header[1].split())
pixels = header[3]
left, top, right, bottom = (int(v) for v in frame)
blackRows = 0
for y in range(top + 40, bottom - 15):
	run = 0
	for x in range(left + 20, left + 120):
		offset = (y * width + x) * 3
		if pixels[offset:offset + 3] == b"\0\0\0":
			run += 1
	if run >= 15:
		blackRows += 1

print("window", frame, "- selected:", selected,
	"- rows with a selected name in view:", blackRows)
if selected != [DIR + "/" + NAME]:
	print("FAIL: %s is not selected" % NAME)
	sys.exit(1)
if blackRows < 5:
	print("FAIL: %s is selected but not in view" % NAME)
	sys.exit(1)
print("PASS")
sys.exit(0)

#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# Ticket #4079: "Freeze transformation" on a shape whose path is shared with
# another shape reset the shape's transformation without moving the path, so
# the shape jumped onto the other shape.
#
# Runs on the host and drives a QEMU guest with a USB tablet and a QMP socket:
#	freeze_shared_path_test.py "<guest ssh command>" <qmp socket>
#		[Icon-O-Matic binary in the guest]
# e.g.
#	freeze_shared_path_test.py "laneB/guest.sh ssh 3" \
#		~/guests/renku-B-3/qmp ~/t/Icon-O-Matic
#
# The guest needs a running desktop on a 1280x800 screen and "hey". The test
# writes an HVIF icon with two shapes that share one square path, the second
# translated by (20, 20). It moves the document window to a known frame,
# selects the second shape, chooses "Freeze transformation" in the shape menu
# and reads the 64x64 icon preview from a screen dump: the second square must
# still be drawn at (30..50, 30..50).

import json
import os
import socket
import subprocess
import sys
import tempfile
import time

guest = sys.argv[1].split()
qmp_path = sys.argv[2]
app = sys.argv[3] if len(sys.argv) > 3 else "/boot/system/apps/Icon-O-Matic"
W, H = 1280, 800
# window frame set below; positions are relative to its left top corner
FX, FY = 70, 70
SECOND_SHAPE = (30, 327)
SHAPE_MENU = (148, 284)
FREEZE_ITEM = (70, 467)
# icon coordinate (40, 40) in the 64x64 preview at (87, 43)
PREVIEW = (87 + 40, 43 + 40)


def coord(v):
	return v + 32


def square(x0, y0, x1, y1):
	# closed path without curves, 4 points
	return [0x0a, 4, coord(x0), coord(y0), coord(x1), coord(y0),
		coord(x1), coord(y1), coord(x0), coord(y1)]


icon = b"ncif" + bytes([1, 3, 255, 0, 0, 1] + square(10, 10, 30, 30)
	+ [2, 10, 0, 1, 0, 0, 10, 0, 1, 0, 0x20, coord(20), coord(20)])


def ssh(command, data=None):
	return subprocess.run(guest + [command], input=data, capture_output=True,
		timeout=60).stdout.decode()


class QMP:
	def __init__(self, path):
		self.s = socket.socket(socket.AF_UNIX)
		self.s.connect(path)
		self.f = self.s.makefile("rw")
		self.f.readline()
		self.cmd("qmp_capabilities")

	def cmd(self, name, **args):
		self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
		self.f.flush()
		while True:
			r = json.loads(self.f.readline())
			if "return" in r or "error" in r:
				return r

	def click(self, x, y):
		x += FX
		y += FY
		self.cmd("input-send-event", events=[
			{"type": "abs", "data": {"axis": "x",
				"value": round(x * 32767 / (W - 1))}},
			{"type": "abs", "data": {"axis": "y",
				"value": round(y * 32767 / (H - 1))}}])
		time.sleep(0.2)
		for down in (True, False):
			self.cmd("input-send-event", events=[
				{"type": "btn", "data": {"button": "left", "down": down}}])
			time.sleep(0.06)
		time.sleep(0.8)

	def pixel(self, x, y):
		with tempfile.TemporaryDirectory(
				dir=os.path.dirname(os.path.abspath(qmp_path))) as d:
			ppm = os.path.join(d, "screen.ppm")
			self.cmd("screendump", filename=ppm)
			time.sleep(0.5)
			data = open(ppm, "rb").read()
		# binary P6 header: magic, width, height, maxval
		fields = data.split(maxsplit=4)
		width = int(fields[1])
		pixels = fields[4]
		offset = ((y + FY) * width + x + FX) * 3
		return tuple(pixels[offset:offset + 3])


ssh("mkdir -p ~/t && cat > ~/t/freeze-shared.hvif", icon)
ssh("kill $(pidof Icon-O-Matic) 2> /dev/null; sleep 1\n"
	"'%s' ~/t/freeze-shared.hvif > /dev/null 2>&1 < /dev/null &" % app)
window = 'Window "freeze-shared.hvif"'
for _ in range(20):
	if "result" in ssh("hey Icon-O-Matic get Title of %s" % window):
		break
	time.sleep(0.5)
ssh("hey Icon-O-Matic set Frame of %s to 'BRect(%d,%d,%d,%d)'"
	% (window, FX, FY, FX + 850, FY + 700))
time.sleep(1)

qmp = QMP(qmp_path)
before = qmp.pixel(*PREVIEW)
qmp.click(*SECOND_SHAPE)
qmp.click(*SHAPE_MENU)
qmp.click(*FREEZE_ITEM)
time.sleep(1)
after = qmp.pixel(*PREVIEW)
# the document is modified: quitting would ask to save it
ssh("kill $(pidof Icon-O-Matic)")

print("second square in the preview before freezing:", before)
print("second square in the preview after freezing: ", after)
red = lambda c: c[0] > 200 and c[1] < 60 and c[2] < 60
if not red(before):
	print("FAIL: setup, the second shape is not where it should be")
	sys.exit(2)
if red(after):
	print("PASS")
	sys.exit(0)
print("FAIL: freezing moved the shape onto the shared path")
sys.exit(1)

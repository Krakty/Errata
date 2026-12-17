#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Haiku ticket #6818: dragging the folder icon of a Tracker window (the
# draggable icon at the right of its menu bar) to another volume moved the
# folder, where dragging the folder's own icon copies it.
#
# This test runs on the host of a QEMU guest with a USB tablet and a QMP
# socket, on a 1280x800 screen. It makes a 32 MiB BFS volume from a disk
# image in the guest, opens a folder of two files at (100,200)-(500,500)
# and the volume at (700,200)-(1100,500), drags the folder icon of the
# first window into the second, and checks that the folder is still in the
# home folder and that a copy is on the volume. The volume is removed at
# the end.
#
# Usage: folder_icon_drag_volume_test.py <QMP socket> <ssh command...>
import json
import socket
import subprocess
import sys
import time

WIDTH, HEIGHT = 1280, 800
FOLDER_ICON = (490, 210)
DROP = (900, 400)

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


def guest(script):
	return subprocess.run(ssh + [script], capture_output=True,
		text=True, timeout=120).stdout


command("qmp_capabilities")
guest("mkdir -p ~/folder_icon_test_image; cd ~/folder_icon_test_image"
	"; dd if=/dev/zero of=v.img bs=1M count=32 2> /dev/null"
	"; diskimage register v.img > /dev/null"
	"; id=$(diskimage list | awk '/folder_icon_test_image/{print $1}')"
	"; mkfs -t bfs -q /dev/disk/virtual/files/$id/raw IconTestVol"
	" > /dev/null 2>&1; mountvolume IconTestVol > /dev/null 2>&1"
	"; rm -rf ~/icon_drag; mkdir ~/icon_drag"
	"; echo a > ~/icon_drag/a; echo b > ~/icon_drag/b"
	"; open ~/icon_drag; sleep 2"
	"; hey Tracker set Frame of Window icon_drag to 'BRect(100,200,500,500)'"
	" > /dev/null; open /IconTestVol; sleep 2"
	"; hey Tracker set Frame of Window IconTestVol"
	" to 'BRect(700,200,1100,500)' > /dev/null; sleep 1")

# activate the source window, then drag its folder icon
move(300, 400)
time.sleep(0.2)
button(True)
button(False)
time.sleep(0.3)
x, y = FOLDER_ICON
move(x, y)
time.sleep(0.2)
button(True)
time.sleep(0.3)
for step in range(1, 21):
	move(x + (DROP[0] - x) * step / 20, y + (DROP[1] - y) * step / 20)
	time.sleep(0.03)
time.sleep(0.3)
button(False)
time.sleep(4)

output = guest("echo home: $(ls ~/icon_drag 2>&1 | tr '\\n' ' ')"
	"; echo volume: $(ls /IconTestVol/icon_drag 2>&1 | tr '\\n' ' ')")
guest("hey Tracker quit Window icon_drag > /dev/null 2>&1"
	"; hey Tracker quit Window IconTestVol > /dev/null 2>&1; sleep 1"
	"; unmount /IconTestVol"
	"; for i in $(diskimage list | awk '/folder_icon_test_image/{print $1}');"
	" do diskimage unregister $i > /dev/null; done"
	"; rm -rf ~/folder_icon_test_image ~/icon_drag")

print(output.strip())
home = output.split("home:", 1)[1].split("\n", 1)[0].split()
volume = output.split("volume:", 1)[1].split()
if home != ["a", "b"]:
	print("FAIL: the folder was moved off its volume")
	sys.exit(1)
if volume != ["a", "b"]:
	print("FAIL: the folder was not copied to the other volume")
	sys.exit(1)
print("PASS: the folder was copied")
sys.exit(0)

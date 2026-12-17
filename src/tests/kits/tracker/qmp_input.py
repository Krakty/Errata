#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Drives the keyboard and the absolute pointer (usb-tablet) of a QEMU guest
# through its QMP socket, for the host-driven Tracker tests in this folder.
#
# The HMP "mouse_move" command sends relative motion, which QEMU gives to the
# PS/2 mouse rather than to a USB tablet, and Haiku then applies its mouse
# speed and acceleration to it. QMP input-send-event with absolute axes puts
# the pointer at an exact screen position instead. The guest needs
# "-device qemu-xhci -device usb-tablet -qmp unix:<path>,server=on,wait=off".
#
# Usage: qmp_input.py <QMP socket> [--screen WxH] <command> [args] [, <command> ...]
#   move X Y              move the pointer to pixel X,Y
#   down [button]         press a button (left, right, middle)
#   up [button]           release a button
#   click X Y [button]    move, press, release
#   path X1 Y1 X2 Y2 [steps]   move from 1 to 2 in steps (button state kept)
#   key KEY...            press and release keys, QEMU qcodes; "alt-o" style
#                         combinations allowed
#   sleep S               wait S seconds
#   screendump FILE       write a PPM screen dump
# The screen defaults to 1280x800.
import json
import socket
import sys
import time


class QMP:
	def __init__(self, path):
		self.sock = socket.socket(socket.AF_UNIX)
		self.sock.connect(path)
		self.file = self.sock.makefile("rw")
		self.file.readline()
		self.command("qmp_capabilities")

	def command(self, name, **arguments):
		self.file.write(json.dumps({"execute": name,
			"arguments": arguments}) + "\n")
		self.file.flush()
		while True:
			reply = json.loads(self.file.readline())
			if "error" in reply:
				sys.exit("QMP %s: %s" % (name, reply["error"]))
			if "return" in reply:
				return reply["return"]


def main(args):
	qmp = QMP(args.pop(0))
	width, height = 1280, 800
	if args and args[0] == "--screen":
		width, height = map(int, args[1].split("x"))
		args = args[2:]

	def axis(value, size):
		return int(round(float(value) * 32767 / (size - 1)))

	def move(x, y):
		qmp.command("input-send-event", events=[
			{"type": "abs", "data": {"axis": "x", "value": axis(x, width)}},
			{"type": "abs", "data": {"axis": "y", "value": axis(y, height)}}])

	def button(name, down):
		qmp.command("input-send-event", events=[
			{"type": "btn", "data": {"button": name, "down": down}}])

	def run(command):
		name, rest = command[0], command[1:]
		if name == "move":
			move(*rest[:2])
		elif name in ("down", "up"):
			button(rest[0] if rest else "left", name == "down")
		elif name == "click":
			move(*rest[:2])
			time.sleep(0.15)
			which = rest[2] if len(rest) > 2 else "left"
			button(which, True)
			time.sleep(0.06)
			button(which, False)
		elif name == "path":
			x1, y1, x2, y2 = map(float, rest[:4])
			steps = int(rest[4]) if len(rest) > 4 else 20
			for i in range(1, steps + 1):
				move(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps)
				time.sleep(0.03)
		elif name == "key":
			for combination in rest:
				qmp.command("send-key", keys=[{"type": "qcode", "data": key}
					for key in combination.split("-")])
				time.sleep(0.12)
		elif name == "sleep":
			time.sleep(float(rest[0]))
		elif name == "screendump":
			qmp.command("screendump", filename=rest[0])
		else:
			sys.exit("unknown command " + name)

	command = []
	for arg in args + [","]:
		if arg == ",":
			if command:
				run(command)
				time.sleep(0.1)
			command = []
		else:
			command.append(arg)


if __name__ == "__main__":
	main(sys.argv[1:])

#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""A small POP3 (RFC 1939) server for testing the mail_daemon POP3 add-on.

It serves the *.eml files of a spool directory as one maildrop, in name order,
with the file name (without .eml) as the UIDL. A new connection re-reads the
directory, so a test can add mail by writing a file. DELE marks a message,
QUIT removes the marked files (renamed to *.eml.deleted). Any user name and
password is accepted. Each client command and every deletion is logged to
standard output.

Implements USER, PASS, CAPA, STAT, LIST, UIDL, RETR, TOP, DELE, RSET, NOOP and
QUIT.

Fault injection:
	--drop-on WORD[:N]   close the connection without an answer the first N
	                     times (default 1) a command starts with WORD
	--close-after WORD[:N]
	                     answer the command, then close the connection the
	                     first N times (default 1) it starts with WORD

Usage: pop3_test_server.py --spool DIR [--port PORT] [--bind ADDRESS]
"""

import argparse
import os
import socketserver
import threading

LOCK = threading.Lock()
OPTIONS = None
DROPS = {}
CLOSES = {}


def log(*args):
	with LOCK:
		print(*args, flush=True)


def load():
	messages = []
	for name in sorted(os.listdir(OPTIONS.spool)):
		if not name.endswith(".eml"):
			continue
		path = os.path.join(OPTIONS.spool, name)
		with open(path, "rb") as file:
			data = file.read()
		data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
		if not data.endswith(b"\r\n"):
			data += b"\r\n"
		messages.append({"uid": name[:-4], "path": path, "data": data,
			"deleted": False})
	return messages


def take(table, word):
	with LOCK:
		for key, count in table.items():
			if count > 0 and word.upper().startswith(key.upper()):
				table[key] = count - 1
				return True
	return False


class Handler(socketserver.StreamRequestHandler):
	def send(self, data):
		if isinstance(data, str):
			data = data.encode()
		self.wfile.write(data)

	def handle(self):
		peer = "%s:%d" % self.client_address
		log("CONNECT", peer)
		with LOCK:
			self.messages = load()
		self.send("+OK RenkuOS POP3 test server ready\r\n")
		while True:
			raw = self.rfile.readline()
			if not raw:
				break
			line = raw.decode("utf-8", "replace").rstrip("\r\n")
			if line.upper().startswith("PASS"):
				log("C: PASS ***")
			else:
				log("C:", line)
			if take(DROPS, line):
				log("DROP", peer, "on", line)
				break
			if not self.command(line):
				break
			if take(CLOSES, line):
				log("CLOSE", peer, "after", line)
				break
		log("DISCONNECT", peer)

	def message(self, arg):
		try:
			index = int(arg)
		except (TypeError, ValueError):
			return None
		if index < 1 or index > len(self.messages):
			return None
		m = self.messages[index - 1]
		return None if m["deleted"] else m

	def command(self, line):
		words = line.split()
		if not words:
			self.send("-ERR empty command\r\n")
			return True
		name = words[0].upper()
		arg = words[1] if len(words) > 1 else None
		live = [(i, m) for i, m in enumerate(self.messages, 1)
			if not m["deleted"]]

		if name == "CAPA":
			self.send("+OK capabilities\r\nUSER\r\nUIDL\r\nTOP\r\n.\r\n")
		elif name in ("USER", "PASS", "NOOP", "APOP"):
			self.send("+OK\r\n")
		elif name == "STAT":
			self.send("+OK %d %d\r\n" % (len(live),
				sum(len(m["data"]) for i, m in live)))
		elif name in ("LIST", "UIDL"):
			def value(m):
				return len(m["data"]) if name == "LIST" else m["uid"]
			if arg is not None:
				m = self.message(arg)
				if m is None:
					self.send("-ERR no such message\r\n")
				else:
					self.send("+OK %s %s\r\n" % (arg, value(m)))
			else:
				out = "+OK %d messages\r\n" % len(live)
				for i, m in live:
					out += "%d %s\r\n" % (i, value(m))
				self.send(out + ".\r\n")
		elif name in ("RETR", "TOP"):
			m = self.message(arg)
			if m is None:
				self.send("-ERR no such message\r\n")
				return True
			data = m["data"]
			if name == "TOP":
				lines = int(words[2]) if len(words) > 2 else 0
				split = data.find(b"\r\n\r\n")
				header = data[:split + 4] if split >= 0 else data
				body = data[split + 4:] if split >= 0 else b""
				body_lines = body.split(b"\r\n")[:lines]
				data = header + b"".join(l + b"\r\n" for l in body_lines)
			# byte-stuff lines that start with "."
			stuffed = b"\r\n".join((b"." + l if l.startswith(b".") else l)
				for l in data[:-2].split(b"\r\n")) + b"\r\n"
			self.send(b"+OK %d octets\r\n" % len(m["data"]) + stuffed
				+ b".\r\n")
		elif name == "DELE":
			m = self.message(arg)
			if m is None:
				self.send("-ERR no such message\r\n")
			else:
				m["deleted"] = True
				log("MARKED", m["uid"])
				self.send("+OK marked\r\n")
		elif name == "RSET":
			for m in self.messages:
				m["deleted"] = False
			self.send("+OK\r\n")
		elif name == "QUIT":
			with LOCK:
				for m in self.messages:
					if m["deleted"] and os.path.exists(m["path"]):
						os.rename(m["path"], m["path"] + ".deleted")
						print("DELETED", m["uid"], flush=True)
			self.send("+OK bye\r\n")
			return False
		else:
			self.send("-ERR unknown command\r\n")
		return True


class Server(socketserver.ThreadingTCPServer):
	allow_reuse_address = True
	daemon_threads = True


def main():
	global OPTIONS
	parser = argparse.ArgumentParser()
	parser.add_argument("--port", type=int, default=1110)
	parser.add_argument("--bind", default="127.0.0.1")
	parser.add_argument("--spool", required=True)
	parser.add_argument("--drop-on", action="append", default=[])
	parser.add_argument("--close-after", action="append", default=[])
	OPTIONS = parser.parse_args()
	for table, specs in ((DROPS, OPTIONS.drop_on),
			(CLOSES, OPTIONS.close_after)):
		for spec in specs:
			word, _, count = spec.partition(":")
			table[word] = int(count) if count else 1

	server = Server((OPTIONS.bind, OPTIONS.port), Handler)
	log("LISTEN %s:%d, %d messages" % (OPTIONS.bind, OPTIONS.port,
		len(load())))
	try:
		server.serve_forever()
	except KeyboardInterrupt:
		pass


if __name__ == "__main__":
	main()

#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""A small IMAP4rev1 server for testing the mail_daemon IMAP add-on.

It serves one mailbox, INBOX, with a few messages, accepts any user name and
password, and keeps the message flags in memory. Each client command and the
flags after every change are logged to standard output, so a test can see what
the add-on did on the server.

It implements what the IMAP add-on uses: CAPABILITY, LOGIN, LIST, LSUB,
SELECT, EXAMINE, (UID) FETCH, UID STORE, NOOP, CHECK, EXPUNGE and LOGOUT.

Usage: imap_test_server.py [--port PORT] [--messages N] [--seen UID,...]
"""

import argparse
import re
import socketserver
import sys
import threading

LOCK = threading.Lock()
MESSAGES = []		# dicts: uid, flags (set), data (bytes)
UIDVALIDITY = 1


def log(*args):
	with LOCK:
		print(*args, flush=True)


def make_message(uid):
	body = ("Message %d of the IMAP flag test.\r\n" % uid).encode()
	header = ("From: Tester <tester@example.invalid>\r\n"
		"To: user@example.invalid\r\n"
		"Subject: IMAP test message %d\r\n"
		"Date: Thu, 17 Dec 2026 10:%02d:00 +0000\r\n"
		"Message-ID: <imap-test-%d@example.invalid>\r\n"
		"MIME-Version: 1.0\r\n"
		"Content-Type: text/plain; charset=us-ascii\r\n"
		"\r\n" % (uid, uid % 60, uid)).encode()
	return header, body


def flag_string(flags):
	return "(" + " ".join(sorted(flags)) + ")"


def dump_flags():
	log("FLAGS-STATE " + " ".join("%d=%s" % (m["uid"], flag_string(m["flags"]))
		for m in MESSAGES))


def tokenize(line):
	"""Splits an IMAP command line into atoms, quoted strings and lists."""
	tokens = []
	stack = [tokens]
	i = 0
	while i < len(line):
		c = line[i]
		if c == " ":
			i += 1
		elif c == "(":
			new = []
			stack[-1].append(new)
			stack.append(new)
			i += 1
		elif c == ")":
			stack.pop()
			i += 1
		elif c == '"':
			j = i + 1
			s = ""
			while line[j] != '"':
				if line[j] == "\\":
					j += 1
				s += line[j]
				j += 1
			stack[-1].append(s)
			i = j + 1
		else:
			j = i
			depth = 0
			while j < len(line) and (line[j] not in " ()" or depth > 0):
				if line[j] == "[":
					depth += 1
				elif line[j] == "]":
					depth -= 1
				j += 1
			stack[-1].append(line[i:j])
			i = j
	return tokens


def parse_set(text, uid_mode):
	"""Returns the messages (1-based sequence, message) in an IMAP set."""
	result = []
	count = len(MESSAGES)
	for part in text.split(","):
		if ":" in part:
			a, b = part.split(":")
		else:
			a = b = part
		if uid_mode:
			top = MESSAGES[-1]["uid"] if MESSAGES else 0
			lo = top if a == "*" else int(a)
			hi = top if b == "*" else int(b)
			lo, hi = min(lo, hi), max(lo, hi)
			for seq, m in enumerate(MESSAGES, 1):
				if lo <= m["uid"] <= hi:
					result.append((seq, m))
		else:
			lo = count if a == "*" else int(a)
			hi = count if b == "*" else int(b)
			lo, hi = min(lo, hi), max(lo, hi)
			for seq in range(max(lo, 1), min(hi, count) + 1):
				result.append((seq, MESSAGES[seq - 1]))
	return result


class Handler(socketserver.StreamRequestHandler):
	def send(self, data):
		if isinstance(data, str):
			data = data.encode()
		self.wfile.write(data)

	def handle(self):
		peer = "%s:%d" % self.client_address
		log("CONNECT", peer)
		self.send("* OK [CAPABILITY IMAP4rev1] RenkuOS IMAP test server\r\n")
		while True:
			raw = self.rfile.readline()
			if not raw:
				break
			line = raw.decode("utf-8", "replace").rstrip("\r\n")
			words = line.split(" ")
			if len(words) > 1 and words[1].upper() == "LOGIN":
				log("C:", words[0], "LOGIN ***")
			else:
				log("C:", line)
			try:
				if not self.command(line):
					break
			except Exception as error:
				tag = line.split(" ")[0] if line else "*"
				log("ERROR", repr(error))
				self.send("%s BAD %s\r\n" % (tag, error))
		log("DISCONNECT", peer)

	def command(self, line):
		tokens = tokenize(line)
		if len(tokens) < 2:
			self.send("* BAD empty command\r\n")
			return True
		tag, name = tokens[0], tokens[1].upper()
		args = tokens[2:]
		uid_mode = False
		if name == "UID":
			uid_mode = True
			name = args[0].upper()
			args = args[1:]

		if name == "CAPABILITY":
			self.send("* CAPABILITY IMAP4rev1\r\n%s OK done\r\n" % tag)
		elif name == "LOGIN":
			self.send("%s OK [CAPABILITY IMAP4rev1] logged in\r\n" % tag)
		elif name in ("LIST", "LSUB"):
			self.send('* %s (\\HasNoChildren) "/" "INBOX"\r\n%s OK done\r\n'
				% (name, tag))
		elif name in ("SELECT", "EXAMINE"):
			with LOCK:
				count = len(MESSAGES)
				nextUID = (MESSAGES[-1]["uid"] + 1) if MESSAGES else 1
			self.send("* FLAGS (\\Answered \\Flagged \\Deleted \\Seen \\Draft)\r\n"
				"* %d EXISTS\r\n* 0 RECENT\r\n"
				"* OK [UIDVALIDITY %d] UIDs valid\r\n"
				"* OK [UIDNEXT %d] next UID\r\n"
				"%s OK [READ-WRITE] selected\r\n"
				% (count, UIDVALIDITY, nextUID, tag))
		elif name == "FETCH":
			self.fetch(tag, args, uid_mode)
		elif name == "STORE":
			self.store(tag, args, uid_mode)
		elif name in ("NOOP", "CHECK", "EXPUNGE", "SUBSCRIBE", "ID"):
			self.send("%s OK done\r\n" % tag)
		elif name == "LOGOUT":
			self.send("* BYE bye\r\n%s OK done\r\n" % tag)
			return False
		else:
			self.send("%s BAD unknown command %s\r\n" % (tag, name))
		return True

	def fetch(self, tag, args, uid_mode):
		items = args[1] if isinstance(args[1], list) else [args[1]]
		items = [i.upper() for i in items]
		with LOCK:
			selected = parse_set(args[0], uid_mode)
		for seq, m in selected:
			header, body = make_message(m["uid"])
			parts = []
			data = []
			if uid_mode or "UID" in items:
				parts.append("UID %d" % m["uid"])
			for item in items:
				if item == "FLAGS":
					parts.append("FLAGS " + flag_string(m["flags"]))
				elif item == "RFC822.SIZE":
					parts.append("RFC822.SIZE %d" % (len(header) + len(body)))
				elif item in ("RFC822.HEADER", "BODY.PEEK[HEADER]", "BODY[HEADER]"):
					name = "RFC822.HEADER" if item.startswith("RFC") \
						else "BODY[HEADER]"
					data.append((name, header))
				elif item in ("BODY.PEEK[TEXT]", "BODY[TEXT]"):
					data.append(("BODY[TEXT]", body))
				elif item in ("BODY.PEEK[]", "BODY[]", "RFC822"):
					data.append(("BODY[]", header + body))
			out = ("* %d FETCH (" % seq + " ".join(parts)).encode()
			for name, blob in data:
				out += (" %s {%d}\r\n" % (name, len(blob))).encode() + blob
			out += b")\r\n"
			self.send(out)
		self.send("%s OK fetch done\r\n" % tag)

	def store(self, tag, args, uid_mode):
		mode = args[1].upper()
		flags = args[2] if isinstance(args[2], list) else [args[2]]
		flags = set(f for f in flags if f)
		with LOCK:
			selected = parse_set(args[0], uid_mode)
			for seq, m in selected:
				if mode.startswith("+"):
					m["flags"] |= flags
				elif mode.startswith("-"):
					m["flags"] -= flags
				else:
					m["flags"] = set(flags)
		for seq, m in selected:
			if ".SILENT" not in mode:
				self.send("* %d FETCH (UID %d FLAGS %s)\r\n"
					% (seq, m["uid"], flag_string(m["flags"])))
		self.send("%s OK store done\r\n" % tag)
		dump_flags()


class Server(socketserver.ThreadingTCPServer):
	allow_reuse_address = True
	daemon_threads = True


def main():
	parser = argparse.ArgumentParser()
	parser.add_argument("--port", type=int, default=1143)
	parser.add_argument("--bind", default="127.0.0.1")
	parser.add_argument("--messages", type=int, default=3)
	parser.add_argument("--seen", default="",
		help="comma separated UIDs that start out \\Seen")
	options = parser.parse_args()

	seen = set(int(u) for u in options.seen.split(",") if u)
	for uid in range(1, options.messages + 1):
		MESSAGES.append({"uid": uid,
			"flags": {"\\Seen"} if uid in seen else set()})

	server = Server((options.bind, options.port), Handler)
	log("LISTEN %s:%d" % (options.bind, options.port))
	dump_flags()
	try:
		server.serve_forever()
	except KeyboardInterrupt:
		pass


if __name__ == "__main__":
	main()

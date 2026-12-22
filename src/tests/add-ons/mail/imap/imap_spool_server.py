#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""An IMAP4rev1 test server with several folders, served from a spool directory.

This is an extended copy of imap_test_server.py for tests that need more than
one INBOX with generated messages: real sample mails, several folders, folder
subscriptions, mail that arrives while the mail_daemon runs, and a server that
drops the connection.

Spool layout (re-read on every SELECT, EXAMINE, NOOP, LIST and LSUB, so a test
can add mail by writing a file):
	<spool>/<folder>/<uid>.eml         a message, flags ()
	<spool>/<folder>/<uid>.seen.eml    a message that starts out \\Seen
	<spool>/subscriptions              subscribed folders, one per line
	                                   (all folders when the file is missing)
Folder directory names use "." for the hierarchy separator "/" in the
mailbox name, e.g. "[Gmail].Starred" is mailbox "[Gmail]/Starred".

Any user name and password is accepted. Every client command, connect,
disconnect and flag change is logged to standard output.

Fault injection:
	--drop-on WORD[:N]   close the connection without an answer the first N
	                     times (default 1) a command contains WORD
	--refuse N           close the first N connections right after accepting
	--dovecot            answer like Dovecot (mailbox.org): capabilities in
	                     the greeting and a long list in the LOGIN reply,
	                     an untagged ID reply

Control port (--control PORT, same bind address), one command per line,
answered with "ok" or "error ...":
	offline              close every new connection right after accepting,
	                     as if the network were down
	online               serve connections again
	deliver FOLDER       add a new message to FOLDER (next UID)

Usage: imap_spool_server.py --spool DIR [--port PORT] [--bind ADDRESS]
		[--control PORT]
"""

import argparse
import os
import re
import socketserver
import threading

LOCK = threading.Lock()
OPTIONS = None
FOLDERS = {}		# name -> {"uidvalidity": int, "messages": [dict]}
FLAGS = {}			# (folder, uid) -> set, survives rescans
DROPS = {}			# word -> remaining count
REFUSE = [0]
DOVECOT_GREETING = ("IMAP4rev1 SASL-IR LOGIN-REFERRALS ID ENABLE IDLE UIDPLUS "
	"LITERAL+ AUTH=PLAIN AUTH=LOGIN")
DOVECOT_LOGIN = ("IMAP4rev1 SASL-IR LOGIN-REFERRALS ID ENABLE IDLE SORT "
	"SORT=DISPLAY THREAD=REFERENCES THREAD=REFS THREAD=ORDEREDSUBJECT "
	"MULTIAPPEND URL-PARTIAL CATENATE UNSELECT CHILDREN NAMESPACE UIDPLUS "
	"LIST-EXTENDED I18NLEVEL=1 CONDSTORE QRESYNC ESEARCH ESORT SEARCHRES "
	"WITHIN CONTEXT=SEARCH LIST-STATUS BINARY MOVE SNIPPET=FUZZY "
	"PREVIEW=FUZZY PREVIEW STATUS=SIZE SAVEDATE SEARCH=X-MIMEPART XDOVECOT "
	"ACL UIDPLUS LITERAL+ NOTIFY SPECIAL-USE FILTER=SIEVE COMPRESS=DEFLATE "
	"XAPPLEPUSHSERVICE QUOTA ACL RIGHTS=texk")
OFFLINE = [False]


def log(*args):
	with LOCK:
		print(*args, flush=True)


def folder_dir_to_name(name):
	return name.replace(".", "/")


def scan():
	"""Re-reads the spool directory. Call with LOCK held."""
	spool = OPTIONS.spool
	seen_names = set()
	for entry in sorted(os.listdir(spool)):
		path = os.path.join(spool, entry)
		if not os.path.isdir(path):
			continue
		name = folder_dir_to_name(entry)
		seen_names.add(name)
		folder = FOLDERS.setdefault(name, {"uidvalidity": 1 + len(FOLDERS),
			"messages": []})
		messages = []
		for file in os.listdir(path):
			match = re.match(r"^(\d+)(\.seen)?\.eml$", file)
			if match is None:
				continue
			uid = int(match.group(1))
			key = (name, uid)
			if key not in FLAGS:
				FLAGS[key] = {"\\Seen"} if match.group(2) else set()
			if "\\Deleted-Expunged" in FLAGS[key]:
				continue
			messages.append({"uid": uid, "path": os.path.join(path, file)})
		messages.sort(key=lambda m: m["uid"])
		folder["messages"] = messages
	for name in list(FOLDERS):
		if name not in seen_names:
			del FOLDERS[name]


def subscriptions():
	path = os.path.join(OPTIONS.spool, "subscriptions")
	if not os.path.exists(path):
		return sorted(FOLDERS)
	with open(path) as file:
		wanted = [line.strip() for line in file if line.strip()]
	return [name for name in wanted if name in FOLDERS]


def read_message(m):
	with open(m["path"], "rb") as file:
		data = file.read()
	# IMAP wants CRLF line ends.
	data = data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
	split = data.find(b"\r\n\r\n")
	if split < 0:
		return data, b""
	return data[:split + 4], data[split + 4:]


def flag_string(flags):
	return "(" + " ".join(sorted(f for f in flags if not f.endswith(
		"-Expunged"))) + ")"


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


def parse_set(messages, text, uid_mode):
	"""Returns the messages (1-based sequence, message) in an IMAP set."""
	result = []
	count = len(messages)
	for part in text.split(","):
		if ":" in part:
			a, b = part.split(":")
		else:
			a = b = part
		if uid_mode:
			top = messages[-1]["uid"] if messages else 0
			lo = top if a == "*" else int(a)
			hi = top if b == "*" else int(b)
			lo, hi = min(lo, hi), max(lo, hi)
			for seq, m in enumerate(messages, 1):
				if lo <= m["uid"] <= hi:
					result.append((seq, m))
		else:
			lo = count if a == "*" else int(a)
			hi = count if b == "*" else int(b)
			lo, hi = min(lo, hi), max(lo, hi)
			for seq in range(max(lo, 1), min(hi, count) + 1):
				result.append((seq, messages[seq - 1]))
	return result


class Drop(Exception):
	pass


class Handler(socketserver.StreamRequestHandler):
	def send(self, data):
		if isinstance(data, str):
			data = data.encode()
		self.wfile.write(data)

	def handle(self):
		peer = "%s:%d" % self.client_address
		with LOCK:
			refuse = REFUSE[0] > 0 or OFFLINE[0]
			if REFUSE[0] > 0:
				REFUSE[0] -= 1
		if refuse:
			log("REFUSE", peer)
			return
		log("CONNECT", peer)
		self.selected = None
		if OPTIONS.dovecot:
			self.send("* OK [CAPABILITY %s] Dovecot ready.\r\n"
				% DOVECOT_GREETING)
		else:
			self.send("* OK [CAPABILITY IMAP4rev1] RenkuOS IMAP spool test "
				"server\r\n")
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
			if self.should_drop(line):
				log("DROP", peer, "on", line)
				break
			try:
				if not self.command(line):
					break
			except Exception as error:
				tag = line.split(" ")[0] if line else "*"
				log("ERROR", repr(error))
				self.send("%s BAD %s\r\n" % (tag, error))
		log("DISCONNECT", peer)

	def should_drop(self, line):
		with LOCK:
			for word, count in DROPS.items():
				if count > 0 and word.upper() in line.upper():
					DROPS[word] = count - 1
					return True
		return False

	def messages(self):
		folder = FOLDERS.get(self.selected)
		return folder["messages"] if folder else []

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

		capabilities = DOVECOT_LOGIN if OPTIONS.dovecot else "IMAP4rev1"
		if name == "CAPABILITY":
			self.send("* CAPABILITY %s\r\n%s OK done\r\n"
				% (capabilities, tag))
		elif name == "LOGIN":
			self.send("%s OK [CAPABILITY %s] Logged in\r\n"
				% (tag, capabilities))
		elif name == "ID" and OPTIONS.dovecot:
			self.send('* ID ("name" "Dovecot")\r\n%s OK ID completed.\r\n'
				% tag)
		elif name in ("LIST", "LSUB"):
			with LOCK:
				scan()
				names = sorted(FOLDERS) if name == "LIST" else subscriptions()
			out = ""
			for folder in names:
				out += '* %s (\\HasNoChildren) "/" "%s"\r\n' % (name, folder)
			self.send(out + "%s OK done\r\n" % tag)
		elif name in ("SELECT", "EXAMINE"):
			mailbox = args[0]
			if mailbox.upper() == "INBOX":
				mailbox = "INBOX"
			with LOCK:
				scan()
				folder = FOLDERS.get(mailbox)
				if folder is not None:
					count = len(folder["messages"])
					nextUID = (folder["messages"][-1]["uid"] + 1) \
						if folder["messages"] else 1
					validity = folder["uidvalidity"]
			if folder is None:
				self.selected = None
				self.send("%s NO no such mailbox\r\n" % tag)
				return True
			self.selected = mailbox
			self.send("* FLAGS (\\Answered \\Flagged \\Deleted \\Seen \\Draft)\r\n"
				"* %d EXISTS\r\n* 0 RECENT\r\n"
				"* OK [UIDVALIDITY %d] UIDs valid\r\n"
				"* OK [UIDNEXT %d] next UID\r\n"
				"%s OK [READ-WRITE] selected\r\n"
				% (count, validity, nextUID, tag))
		elif name == "NOOP":
			with LOCK:
				old = len(self.messages())
				scan()
				new = len(self.messages())
			if self.selected and new != old:
				self.send("* %d EXISTS\r\n" % new)
			self.send("%s OK done\r\n" % tag)
		elif name == "FETCH":
			self.fetch(tag, args, uid_mode)
		elif name == "STORE":
			self.store(tag, args, uid_mode)
		elif name == "EXPUNGE":
			self.expunge(tag)
		elif name in ("CHECK", "SUBSCRIBE", "UNSUBSCRIBE", "ID"):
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
			selected = parse_set(self.messages(), args[0], uid_mode)
		for seq, m in selected:
			header, body = read_message(m)
			flags = FLAGS[(self.selected, m["uid"])]
			parts = []
			data = []
			if uid_mode or "UID" in items:
				parts.append("UID %d" % m["uid"])
			for item in items:
				if item == "FLAGS":
					parts.append("FLAGS " + flag_string(flags))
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
			selected = parse_set(self.messages(), args[0], uid_mode)
			for seq, m in selected:
				key = (self.selected, m["uid"])
				if mode.startswith("+"):
					FLAGS[key] |= flags
				elif mode.startswith("-"):
					FLAGS[key] -= flags
				else:
					FLAGS[key] = set(flags)
		for seq, m in selected:
			if ".SILENT" not in mode:
				self.send("* %d FETCH (UID %d FLAGS %s)\r\n"
					% (seq, m["uid"], flag_string(FLAGS[(self.selected,
						m["uid"])])))
			log("FLAGS %s %d %s" % (self.selected, m["uid"],
				flag_string(FLAGS[(self.selected, m["uid"])])))
		self.send("%s OK store done\r\n" % tag)

	def expunge(self, tag):
		with LOCK:
			messages = self.messages()
			gone = []
			for seq in range(len(messages), 0, -1):
				m = messages[seq - 1]
				key = (self.selected, m["uid"])
				if "\\Deleted" in FLAGS[key]:
					FLAGS[key].add("\\Deleted-Expunged")
					gone.append(seq)
					log("EXPUNGED %s %d" % (self.selected, m["uid"]))
			scan()
		for seq in gone:
			self.send("* %d EXPUNGE\r\n" % seq)
		self.send("%s OK done\r\n" % tag)


def deliver(name):
	"""Writes a new message with the next UID into a folder."""
	with LOCK:
		scan()
		folder = FOLDERS.get(name)
		if folder is None:
			return "error no such folder"
		uids = [m["uid"] for m in folder["messages"]] + [uid for (f, uid)
			in FLAGS if f == name]
		uid = max(uids) + 1 if uids else 1
		path = os.path.join(OPTIONS.spool, name.replace("/", "."),
			"%d.eml" % uid)
		with open(path, "w") as file:
			file.write("From: Tester <tester@example.invalid>\n"
				"To: user@example.invalid\n"
				"Subject: Delivered message %d\n"
				"Date: Thu, 17 Dec 2026 11:%02d:00 +0000\n"
				"Message-ID: <delivered-%d@example.invalid>\n"
				"MIME-Version: 1.0\n"
				"Content-Type: text/plain; charset=us-ascii\n\n"
				"Delivered while the client runs.\n" % (uid, uid % 60, uid))
	log("DELIVERED", name, uid)
	return "ok %d" % uid


class Control(socketserver.StreamRequestHandler):
	def handle(self):
		for raw in self.rfile:
			words = raw.decode().split(None, 1)
			if not words:
				continue
			if words[0] == "offline":
				OFFLINE[0] = True
				reply = "ok"
			elif words[0] == "online":
				OFFLINE[0] = False
				reply = "ok"
			elif words[0] == "deliver" and len(words) == 2:
				reply = deliver(words[1].strip())
			else:
				reply = "error unknown command"
			log("CONTROL", raw.decode().strip(), "->", reply)
			self.wfile.write((reply + "\n").encode())


class Server(socketserver.ThreadingTCPServer):
	allow_reuse_address = True
	daemon_threads = True


def main():
	global OPTIONS
	parser = argparse.ArgumentParser()
	parser.add_argument("--port", type=int, default=1143)
	parser.add_argument("--bind", default="127.0.0.1")
	parser.add_argument("--spool", required=True)
	parser.add_argument("--drop-on", action="append", default=[])
	parser.add_argument("--refuse", type=int, default=0)
	parser.add_argument("--control", type=int)
	parser.add_argument("--dovecot", action="store_true")
	OPTIONS = parser.parse_args()

	for spec in OPTIONS.drop_on:
		word, _, count = spec.partition(":")
		DROPS[word] = int(count) if count else 1
	REFUSE[0] = OPTIONS.refuse

	with LOCK:
		scan()
	server = Server((OPTIONS.bind, OPTIONS.port), Handler)
	if OPTIONS.control:
		control = Server((OPTIONS.bind, OPTIONS.control), Control)
		threading.Thread(target=control.serve_forever, daemon=True).start()
	log("LISTEN %s:%d folders %s" % (OPTIONS.bind, OPTIONS.port,
		", ".join("%s(%d)" % (n, len(f["messages"]))
			for n, f in sorted(FOLDERS.items()))))
	try:
		server.serve_forever()
	except KeyboardInterrupt:
		pass


if __name__ == "__main__":
	main()

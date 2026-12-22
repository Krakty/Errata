#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""A small SMTP/ESMTP (RFC 5321) server for testing the mail_daemon SMTP add-on.

It accepts every message and stores it as <save>/<n>.eml, if --save is given.
Each client command (AUTH data shown as ***) and every stored message are
logged to standard output.

Implements HELO, EHLO, AUTH PLAIN, AUTH LOGIN, MAIL, RCPT, DATA, RSET, NOOP,
VRFY and QUIT. With --auth, EHLO announces "AUTH PLAIN LOGIN" and MAIL is
refused until the client logged in (any user name and password work). With
--tls CERT KEY the whole connection runs over TLS (port 465 style). With
--starttls CERT KEY the connection starts in plain text, EHLO announces
STARTTLS, and AUTH and MAIL are refused before STARTTLS (port 587 style, as
iCloud and most submission servers do).

Fault injection:
	--greeting-delay S   wait S seconds before the greeting
	--refuse             answer the connection with 554 and close it

Usage: smtp_test_server.py [--port PORT] [--bind ADDRESS] [--auth]
		[--tls CERT KEY | --starttls CERT KEY] [--save DIR]
"""

import argparse
import base64
import os
import socketserver
import ssl
import threading
import time

LOCK = threading.Lock()
OPTIONS = None
COUNTER = [0]


def log(*args):
	with LOCK:
		print(*args, flush=True)


def tls_context(files):
	context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
	context.load_cert_chain(files[0], files[1])
	return context


class Handler(socketserver.StreamRequestHandler):
	def setup(self):
		self.secure = False
		if OPTIONS.tls:
			try:
				self.request = tls_context(OPTIONS.tls).wrap_socket(
					self.request, server_side=True)
			except (ssl.SSLError, OSError) as error:
				log("TLS handshake failed:", error)
				self.request.close()
				raise
			self.secure = True
		super().setup()

	def start_tls(self):
		self.send("220 ready to start TLS")
		self.wfile.flush()
		try:
			self.request = tls_context(OPTIONS.starttls).wrap_socket(
				self.request, server_side=True)
		except (ssl.SSLError, OSError) as error:
			log("STARTTLS handshake failed:", error)
			return False
		self.connection = self.request
		self.rfile = self.request.makefile("rb", self.rbufsize)
		self.wfile = socketserver._SocketWriter(self.request)
		self.secure = True
		log("STARTTLS done,", self.request.version())
		return True

	def send(self, text):
		log("S:", text)
		self.wfile.write((text + "\r\n").encode())

	def readline(self):
		raw = self.rfile.readline()
		if not raw:
			return None
		return raw.decode("utf-8", "replace").rstrip("\r\n")

	def handle(self):
		peer = "%s:%d" % self.client_address
		log("CONNECT", peer, "tls" if OPTIONS.tls else "plain")
		self.peer = peer
		if OPTIONS.greeting_delay:
			time.sleep(OPTIONS.greeting_delay)
		if OPTIONS.refuse:
			self.send("554 no service")
			log("DISCONNECT", peer)
			return
		self.send("220 renkuos.test ESMTP RenkuOS SMTP test server")
		self.authenticated = not OPTIONS.auth
		self.sender = None
		self.recipients = []
		while True:
			line = self.readline()
			if line is None:
				break
			if line.upper().startswith("AUTH"):
				log("C:", " ".join(line.split()[:2]), "***")
			else:
				log("C:", line)
			if not self.command(line):
				break
		log("DISCONNECT", peer)

	def command(self, line):
		words = line.split(" ", 1)
		name = words[0].upper()
		arg = words[1] if len(words) > 1 else ""
		if name == "HELO":
			self.send("250 renkuos.test")
		elif name == "EHLO":
			lines = ["renkuos.test", "8BITMIME", "SIZE 10485760"]
			if OPTIONS.starttls and not self.secure:
				lines.append("STARTTLS")
			elif OPTIONS.auth:
				lines.append("AUTH PLAIN LOGIN")
			for text in lines[:-1]:
				self.send("250-" + text)
			self.send("250 " + lines[-1])
		elif name == "STARTTLS":
			if not OPTIONS.starttls or self.secure:
				self.send("502 command not implemented")
				return True
			return self.start_tls()
		elif OPTIONS.starttls and not self.secure \
				and name in ("AUTH", "MAIL", "RCPT", "DATA"):
			self.send("530 5.7.0 must issue a STARTTLS command first")
		elif name == "AUTH":
			self.auth(arg)
		elif name == "MAIL":
			if not self.authenticated:
				self.send("530 authentication required")
				return True
			self.sender = arg
			self.recipients = []
			self.send("250 sender ok")
		elif name == "RCPT":
			if self.sender is None:
				self.send("503 need MAIL first")
				return True
			self.recipients.append(arg)
			self.send("250 recipient ok")
		elif name == "DATA":
			if not self.recipients:
				self.send("503 need RCPT first")
				return True
			self.send("354 end data with <CR><LF>.<CR><LF>")
			self.data()
		elif name == "RSET":
			self.sender = None
			self.recipients = []
			self.send("250 ok")
		elif name in ("NOOP", "VRFY"):
			self.send("250 ok")
		elif name == "QUIT":
			self.send("221 bye")
			return False
		else:
			self.send("502 command not implemented")
		return True

	def auth(self, arg):
		words = arg.split()
		mechanism = words[0].upper() if words else ""
		if mechanism == "PLAIN":
			if len(words) > 1:
				blob = words[1]
			else:
				self.send("334 ")
				blob = self.readline()
			try:
				parts = base64.b64decode(blob).split(b"\0")
				log("AUTH PLAIN user", parts[1].decode())
			except Exception:
				self.send("501 bad base64")
				return
		elif mechanism == "LOGIN":
			self.send("334 VXNlcm5hbWU6")
			user = self.readline()
			self.send("334 UGFzc3dvcmQ6")
			self.readline()
			try:
				log("AUTH LOGIN user", base64.b64decode(user).decode())
			except Exception:
				self.send("501 bad base64")
				return
		else:
			self.send("504 mechanism not supported")
			return
		self.authenticated = True
		self.send("235 2.7.0 authentication successful")

	def data(self):
		lines = []
		while True:
			line = self.readline()
			if line is None or line == ".":
				break
			if line.startswith(".."):
				line = line[1:]
			lines.append(line)
		with LOCK:
			COUNTER[0] += 1
			number = COUNTER[0]
		if OPTIONS.save:
			path = os.path.join(OPTIONS.save, "%d.eml" % number)
			with open(path, "w") as file:
				file.write("\n".join(lines) + "\n")
		log("STORED message %d from %s to %s, %d lines" % (number,
			self.sender, ", ".join(self.recipients), len(lines)))
		self.send("250 queued as %d" % number)


class Server(socketserver.ThreadingTCPServer):
	allow_reuse_address = True
	daemon_threads = True


def main():
	global OPTIONS
	parser = argparse.ArgumentParser()
	parser.add_argument("--port", type=int, default=1025)
	parser.add_argument("--bind", default="127.0.0.1")
	parser.add_argument("--auth", action="store_true")
	parser.add_argument("--tls", nargs=2, metavar=("CERT", "KEY"))
	parser.add_argument("--starttls", nargs=2, metavar=("CERT", "KEY"))
	parser.add_argument("--save")
	parser.add_argument("--greeting-delay", type=float, default=0)
	parser.add_argument("--refuse", action="store_true")
	OPTIONS = parser.parse_args()

	server = Server((OPTIONS.bind, OPTIONS.port), Handler)
	log("LISTEN %s:%d%s%s%s" % (OPTIONS.bind, OPTIONS.port,
		" auth" if OPTIONS.auth else "", " tls" if OPTIONS.tls else "",
		" starttls" if OPTIONS.starttls else ""))
	try:
		server.serve_forever()
	except KeyboardInterrupt:
		pass


if __name__ == "__main__":
	main()

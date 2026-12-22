#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""A small POP3 server for testing the mail_daemon POP3 add-on and filters.

It serves a fixed set of messages to any user name and password and logs
each client command to standard output. Messages are never deleted (DELE is
accepted and ignored), so every new account gets all of them.

Message 1 has the subject "Buy cheap spam now", message 2 "Meeting notes",
message 3 an RFC 2047 encoded subject that decodes to "Zürich spam report",
and message 4 has "spam" only in its body.

Usage: pop3_test_server.py [--port PORT] [--bind ADDRESS]
"""

import argparse
import socketserver


def make_message(number, subject, body):
	return ("From: Tester <tester@example.invalid>\r\n"
		"To: user@example.invalid\r\n"
		"Subject: %s\r\n"
		"Date: Thu, 17 Dec 2026 10:%02d:00 +0000\r\n"
		"Message-ID: <pop3-test-%d@example.invalid>\r\n"
		"MIME-Version: 1.0\r\n"
		"Content-Type: text/plain; charset=us-ascii\r\n"
		"\r\n"
		"%s\r\n" % (subject, number, number, body)).encode()


MESSAGES = [
	make_message(1, "Buy cheap spam now", "Message 1."),
	make_message(2, "Meeting notes", "Message 2."),
	make_message(3, "=?UTF-8?Q?Z=C3=BCrich_spam_report?=", "Message 3."),
	make_message(4, "Lunch", "Subject: spam\r\nThis line is in the body."),
]


class Handler(socketserver.StreamRequestHandler):
	def send(self, line):
		self.wfile.write(line.encode() + b"\r\n")

	def send_message(self, data, lines=None):
		header, _, body = data.partition(b"\r\n\r\n")
		if lines is not None:
			body_lines = body.split(b"\r\n")[:lines]
			body = b"\r\n".join(body_lines)
		data = header + b"\r\n\r\n" + body
		self.wfile.write(b"+OK\r\n")
		for line in data.split(b"\r\n"):
			if line.startswith(b"."):
				line = b"." + line
			self.wfile.write(line + b"\r\n")
		self.wfile.write(b".\r\n")

	def handle(self):
		self.send("+OK POP3 test server ready")
		while True:
			line = self.rfile.readline()
			if not line:
				return
			line = line.decode(errors="replace").strip()
			print("C:", line if not line.upper().startswith("PASS")
				else "PASS ***", flush=True)
			parts = line.split()
			if not parts:
				continue
			command = parts[0].upper()
			if command in ("USER", "PASS", "NOOP", "DELE", "RSET"):
				self.send("+OK")
			elif command == "CAPA":
				self.send("+OK")
				for capability in ("USER", "UIDL", "TOP"):
					self.send(capability)
				self.send(".")
			elif command == "STAT":
				self.send("+OK %d %d" % (len(MESSAGES),
					sum(len(m) for m in MESSAGES)))
			elif command in ("LIST", "UIDL"):
				if len(parts) > 1:
					index = int(parts[1])
					value = len(MESSAGES[index - 1]) if command == "LIST" \
						else "pop3-test-%d" % index
					self.send("+OK %d %s" % (index, value))
					continue
				self.send("+OK")
				for index, message in enumerate(MESSAGES, 1):
					value = len(message) if command == "LIST" \
						else "pop3-test-%d" % index
					self.send("%d %s" % (index, value))
				self.send(".")
			elif command == "RETR":
				self.send_message(MESSAGES[int(parts[1]) - 1])
			elif command == "TOP":
				self.send_message(MESSAGES[int(parts[1]) - 1], int(parts[2]))
			elif command == "QUIT":
				self.send("+OK bye")
				return
			else:
				self.send("-ERR unknown command")


class Server(socketserver.ThreadingTCPServer):
	allow_reuse_address = True
	daemon_threads = True


def main():
	parser = argparse.ArgumentParser()
	parser.add_argument("--port", type=int, default=1110)
	parser.add_argument("--bind", default="127.0.0.1")
	args = parser.parse_args()
	with Server((args.bind, args.port), Handler) as server:
		print("listening on %s:%d" % (args.bind, args.port), flush=True)
		server.serve_forever()


if __name__ == "__main__":
	main()

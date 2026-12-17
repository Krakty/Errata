#!/usr/bin/env python3
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
"""Writes sample mails for the mail_daemon and Mail tests.

Usage: make_sample_mails.py <directory> [first-uid]

Writes <uid>.eml files (as pop3_test_server.py and imap_spool_server.py read
them), one per kind of message, and prints "uid kind" for each.
"""

import os
import sys
from email.message import EmailMessage
from email.mime.application import MIMEApplication
from email.mime.multipart import MIMEMultipart
from email.mime.text import MIMEText

FROM = "Sample Sender <sender@example.invalid>"
TO = "user@example.invalid"
DATE = "Thu, 17 Dec 2026 12:%02d:00 +0000"


def headers(message, uid, subject):
	message["From"] = FROM
	message["To"] = TO
	message["Subject"] = subject
	message["Date"] = DATE % (uid % 60)
	message["Message-ID"] = "<sample-%d@example.invalid>" % uid
	return message


def plain(uid):
	message = EmailMessage()
	message.set_content("A plain text message.\nSecond line.\n")
	return headers(message, uid, "Plain text")


def html_only(uid):
	message = EmailMessage()
	message.set_content("<html><body><p>Only <b>HTML</b> here.</p>"
		"</body></html>\n", subtype="html")
	return headers(message, uid, "HTML only")


def alternative(uid):
	message = EmailMessage()
	message.set_content("The text part of an alternative message.\n")
	message.add_alternative("<html><body><p>The <i>HTML</i> part.</p>"
		"</body></html>\n", subtype="html")
	return headers(message, uid, "Alternative text and HTML")


def html_attachment(uid):
	message = EmailMessage()
	message.set_content("See the attached page and archive.\n")
	message.add_attachment(b"<html><body>attached page</body></html>\n",
		maintype="text", subtype="html", filename="page.html")
	message.add_attachment(bytes(range(256)) * 8,
		maintype="application", subtype="octet-stream", filename="data.bin")
	return headers(message, uid, "HTML and binary attachment")


def related_html_only(uid):
	# multipart/related with an HTML root and an inline image, no text part
	outer = MIMEMultipart("related")
	outer.attach(MIMEText("<html><body><p>Inline image:</p>"
		"<img src=\"cid:pic\"></body></html>\n", "html", "utf-8"))
	image = MIMEApplication(b"GIF89a\x01\x00\x01\x00\x00\x00\x00;",
		"gif", name="pic.gif")
	image.replace_header("Content-Type", "image/gif; name=\"pic.gif\"")
	image["Content-ID"] = "<pic>"
	outer.attach(image)
	return headers(outer, uid, "Related HTML with inline image")


def mixed_alternative(uid):
	outer = MIMEMultipart("mixed")
	alt = MIMEMultipart("alternative")
	alt.attach(MIMEText("Nested text part.\n", "plain", "utf-8"))
	alt.attach(MIMEText("<p>Nested HTML part.</p>\n", "html", "utf-8"))
	outer.attach(alt)
	attachment = MIMEText("attachment text\n", "plain", "utf-8")
	attachment.add_header("Content-Disposition", "attachment",
		filename="notes.txt")
	outer.attach(attachment)
	return headers(outer, uid, "Mixed with nested alternative")


def quoted_printable_latin1(uid):
	message = EmailMessage()
	message.set_content("Grüße aus Köln, été.\n",
		charset="iso-8859-1", cte="quoted-printable")
	return headers(message, uid, "=?iso-8859-1?q?Gr=FC=DFe?=")


def folded_subject(uid):
	# A long subject folded with a tab, as mailing list software does
	text = ("From: %s\nTo: %s\nSubject: [haiku-development] Re: I'm "
		"interested in developing a\n\tproject for Haiku\nDate: %s\n"
		"Message-ID: <sample-%d@example.invalid>\n"
		"References: <a@example.invalid>\n\t<b@example.invalid>\n"
		"MIME-Version: 1.0\nContent-Type: text/plain; charset=us-ascii\n\n"
		"Folded subject.\n" % (FROM, TO, DATE % (uid % 60), uid))
	return text.encode()


def encoded_tab_subject(uid):
	# An encoded word that decodes to a tab and a form feed
	text = ("From: %s\nTo: %s\nSubject: =?utf-8?q?Tab=09inside=0Cand?= "
		"more\nDate: %s\nMessage-ID: <sample-%d@example.invalid>\n"
		"MIME-Version: 1.0\nContent-Type: text/plain; charset=us-ascii\n\n"
		"Encoded control characters in the subject.\n"
		% (FROM, TO, DATE % (uid % 60), uid))
	return text.encode()


def no_content_type_8bit(uid):
	text = ("From: %s\nTo: %s\nSubject: No MIME headers\nDate: %s\n"
		"Message-ID: <sample-%d@example.invalid>\n\n"
		"Body without MIME headers, 8 bit: \xe4\xf6\xfc.\n"
		% (FROM, TO, DATE % (uid % 60), uid))
	return text.encode("latin-1")


def big(uid):
	message = EmailMessage()
	message.set_content(("Line of a big message. " * 3 + "\n") * 2000)
	return headers(message, uid, "Big message")


KINDS = [plain, html_only, alternative, html_attachment, related_html_only,
	mixed_alternative, quoted_printable_latin1, folded_subject,
	encoded_tab_subject, no_content_type_8bit, big]


def main():
	directory = sys.argv[1]
	uid = int(sys.argv[2]) if len(sys.argv) > 2 else 1
	os.makedirs(directory, exist_ok=True)
	for kind in KINDS:
		data = kind(uid)
		if not isinstance(data, bytes):
			data = data.as_bytes()
		with open(os.path.join(directory, "%d.eml" % uid), "wb") as file:
			file.write(data)
		print(uid, kind.__name__)
		uid += 1


if __name__ == "__main__":
	main()

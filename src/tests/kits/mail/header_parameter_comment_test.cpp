/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	MIME header parameters: "(...)" is a comment in a structured header field
	(RFC 822, RFC 2045), but not inside a quoted string. A file name such as
	name="report (final).pdf" must come back whole, and a real comment next
	to a parameter must not end up in its value.

	The test parses mails with such Content-Type and Content-Disposition
	fields, as they arrive, and checks the parameters BMailComponent returns
	and the attachment file names.
*/


#include <stdio.h>
#include <string.h>

#include <DataIO.h>
#include <MailAttachment.h>
#include <MailMessage.h>
#include <Message.h>
#include <String.h>


static int sFailures = 0;


static void
check(const char* what, const char* got, const char* expected)
{
	if (got == NULL)
		got = "(none)";
	if (strcmp(got, expected) == 0)
		printf("ok   %s: \"%s\"\n", what, got);
	else {
		printf("FAIL %s: \"%s\", expected \"%s\"\n", what, got, expected);
		sFailures++;
	}
}


struct Case {
	const char*	header;
	const char*	field;
	const char*	parameter;
	const char*	expected;
	const char*	fileName;
};


int
main()
{
	const Case cases[] = {
		{ "Content-Type: application/pdf; name=\"report (final).pdf\"",
			"Content-Type", "name", "report (final).pdf",
			"report (final).pdf" },
		{ "Content-Type: application/pdf;\r\n"
			"Content-Disposition: attachment;"
			" filename=\"a (b) c (d).txt\"",
			"Content-Disposition", "filename", "a (b) c (d).txt",
			"a (b) c (d).txt" },
		{ "Content-Type: application/pdf; name=\"unbalanced (paren.pdf\"",
			"Content-Type", "name", "unbalanced (paren.pdf",
			"unbalanced (paren.pdf" },
		{ "Content-Type: application/pdf (a comment); name=plain.pdf",
			"Content-Type", "unlabeled", "application/pdf",
			"plain.pdf" },
		{ "Content-Type: application/pdf; name=plain.pdf (a comment)",
			"Content-Type", "name", "plain.pdf", "plain.pdf" },
		{ "Content-Type: application/pdf; name=\"quoted.pdf\" (a comment)",
			"Content-Type", "name", "quoted.pdf", "quoted.pdf" },
		{ "Content-Type: application/pdf;"
			" name=\"nested.pdf\" (a (nested) \\) comment)",
			"Content-Type", "name", "nested.pdf", "nested.pdf" },
	};
	const int count = sizeof(cases) / sizeof(cases[0]);

	for (int i = 0; i < count; i++) {
		const Case& test = cases[i];
		BString mail;
		mail << "From: a@example.com\r\nTo: b@example.com\r\n"
			"Subject: comments\r\nMIME-Version: 1.0\r\n"
			"Content-Type: multipart/mixed; boundary=\"XX\"\r\n\r\n"
			"--XX\r\nContent-Type: text/plain\r\n\r\nbody\r\n"
			"--XX\r\n" << test.header << "\r\n"
			"Content-Transfer-Encoding: base64\r\n\r\nZGF0YQ==\r\n"
			"--XX--\r\n";

		printf("-- %s\n", test.header);
		BMemoryIO input(mail.String(), mail.Length());
		BEmailMessage parsed(&input);
		BMailAttachment* attachment = NULL;
		for (int32 j = 0; j < parsed.CountComponents(); j++) {
			attachment = dynamic_cast<BMailAttachment*>(
				parsed.GetComponent(j));
			if (attachment != NULL)
				break;
		}
		if (attachment == NULL) {
			printf("FAIL: no attachment parsed\n");
			sFailures++;
			continue;
		}

		BMessage structure;
		attachment->HeaderField(test.field, &structure);
		BString what;
		what << test.field << " " << test.parameter;
		check(what.String(), structure.FindString(test.parameter),
			test.expected);

		char name[B_FILE_NAME_LENGTH] = "";
		attachment->FileName(name);
		check("file name", name, test.fileName);
	}

	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

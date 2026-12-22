/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Ticket #4973: an attachment whose file name has non-ASCII characters
	arrived as "attachment" in other mail programs. The Content-Type header
	was rendered as
		Content-Type: application/octet-stream; =?utf-8?q?name=3Db=C3=BCgs.zip?=
	because the unquoted name=value pair was one word, and the whole word went
	into an RFC 2047 encoded word, parameter name included.

	The test renders a mail with such attachments and checks that each name
	parameter is outside the encoded word (name="..."), then parses the mail
	again and checks that the attachment names come back.
*/


#include <stdio.h>
#include <string.h>

#include <DataIO.h>
#include <MailAttachment.h>
#include <MailMessage.h>
#include <String.h>


static int sFailures = 0;


int
main()
{
	const char* names[] = { "b\xc3\xbcgs.zip", "plain.zip", "two words.txt",
		"quote\"and\\backslash.txt", "semi;colon.txt" };
	const int count = sizeof(names) / sizeof(names[0]);

	BEmailMessage mail;
	mail.SetSubject("attachment names");
	mail.SetTo("a@example.com");
	mail.SetFrom("b@example.com");
	mail.SetBodyTextTo("see attachments\n");
	for (int i = 0; i < count; i++) {
		BSimpleMailAttachment* attachment
			= new BSimpleMailAttachment("data", 4);
		attachment->SetHeaderField("Content-Type", "application/zip");
		attachment->SetFileName(names[i]);
		mail.AddComponent(attachment);
	}

	BMallocIO rendered;
	if (mail.RenderToRFC822(&rendered) != B_OK) {
		printf("FAIL: render\n");
		return 1;
	}
	BString text((const char*)rendered.Buffer(), rendered.BufferLength());

	int32 start = 0;
	int found = 0;
	while ((start = text.FindFirst("Content-Type: application/zip", start))
			>= 0) {
		int32 end = text.FindFirst("\r\n", start);
		BString line;
		text.CopyInto(line, start, end - start);
		printf("%s\n", line.String());
		if (line.FindFirst("; name=") < 0) {
			printf("FAIL: no plain name parameter\n");
			sFailures++;
		}
		found++;
		start = end;
	}
	if (found != count) {
		printf("FAIL: %d attachment headers, expected %d\n", found, count);
		sFailures++;
	}

	BMemoryIO input(rendered.Buffer(), rendered.BufferLength());
	BEmailMessage parsed(&input);
	int attachments = 0;
	for (int32 i = 0; i < parsed.CountComponents(); i++) {
		BMailAttachment* attachment
			= dynamic_cast<BMailAttachment*>(parsed.GetComponent(i));
		if (attachment == NULL)
			continue;
		char name[B_FILE_NAME_LENGTH] = "";
		attachment->FileName(name);
		const char* expected = attachments < count ? names[attachments] : "";
		if (strcmp(name, expected) != 0) {
			printf("FAIL: parsed name \"%s\", expected \"%s\"\n", name,
				expected);
			sFailures++;
		} else
			printf("ok: parsed name \"%s\"\n", name);
		attachments++;
	}
	if (attachments != count) {
		printf("FAIL: %d attachments parsed, expected %d\n", attachments,
			count);
		sFailures++;
	}

	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

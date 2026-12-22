/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Ticket #19415: replying to a mail always used the default account, even
	with Mail's "use the account the mail came from" setting.
	BEmailMessage::GetAccountName() read the string attribute MAIL:account
	(which the mail_daemon writes as the account name) as an int32 ID, so it
	never found the account, and ReplyMessage(..., accountFromMail = true)
	kept the default account.

	The test creates two accounts, writes a mail file with the attributes
	the mail_daemon gives a mail received by the second one, and checks
	that a reply to it goes out through the second account. The accounts
	and the mail are removed afterwards.
*/


#include <stdio.h>
#include <string.h>

#include <Directory.h>
#include <E-mail.h>
#include <Entry.h>
#include <File.h>
#include <MailMessage.h>
#include <MailSettings.h>
#include <String.h>


static const char* kMail =
	"From: sender@example.com\r\n"
	"To: second@example.com\r\n"
	"Subject: reply account test\r\n"
	"Message-Id: <reply-account-test@example.com>\r\n"
	"MIME-Version: 1.0\r\n"
	"Content-Type: text/plain; charset=us-ascii\r\n"
	"\r\n"
	"Hello\r\n";


static status_t
make_account(BMailAccountSettings& account, const char* name,
	const char* address)
{
	account.SetName(name);
	account.SetRealName(name);
	account.SetReturnAddress(address);
	account.SetInboundAddOn("POP3");
	account.SetOutboundAddOn("SMTP");
	return account.Save();
}


int
main()
{
	BMailAccountSettings first;
	BMailAccountSettings second;
	// new accounts get their ID from the clock in seconds
	second.SetAccountID(first.AccountID() + 1);
	if (make_account(first, "reply_account_test_first", "first@example.com")
			!= B_OK
		|| make_account(second, "reply_account_test_second",
			"second@example.com") != B_OK) {
		printf("FAIL: could not create the test accounts\n");
		first.Delete();
		second.Delete();
		return 1;
	}
	printf("accounts: first %" B_PRId32 ", second %" B_PRId32 "\n",
		first.AccountID(), second.AccountID());

	const char* path = "/boot/home/reply_account_test_mail";
	int failures = 0;
	{
		BFile file(path, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
		file.Write(kMail, strlen(kMail));
		// what the mail_daemon writes (HaikuMailFormatFilter)
		int32 id = second.AccountID();
		file.WriteAttr(B_MAIL_ATTR_ACCOUNT_ID, B_INT32_TYPE, 0, &id,
			sizeof(id));
		BString name = second.Name();
		file.WriteAttrString(B_MAIL_ATTR_ACCOUNT, &name);
	}

	// as Mail opens a mail
	entry_ref ref;
	get_ref_for_path(path, &ref);
	BEmailMessage mail(&ref);

	BString accountName;
	status_t status = mail.GetAccountName(accountName);
	printf("GetAccountName(): %s, \"%s\"\n", strerror(status),
		accountName.String());
	if (status != B_OK || accountName != second.Name()) {
		printf("FAIL: account name of the mail is not \"%s\"\n",
			second.Name());
		failures++;
	}

	BEmailMessage* reply = mail.ReplyMessage(B_MAIL_REPLY_TO_SENDER, true);
	printf("reply account: %" B_PRId32 "\n", reply->Account());
	if (reply->Account() != second.AccountID()) {
		printf("FAIL: the reply does not use the account of the mail\n");
		failures++;
	}
	delete reply;

	BEntry(path).Remove();
	first.Delete();
	second.Delete();

	printf("%d failures\n", failures);
	return failures == 0 ? 0 : 1;
}

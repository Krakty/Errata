/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Helper for the IMAP add-on tests (imap_custom_status_test.sh).

	imap_test_tool account <name> <server> <port> <destination>
		Creates an enabled IMAP account without SSL, user "user".
	imap_test_tool remove <name>
		Deletes the accounts of that name.
	imap_test_tool check
		Launches the mail_daemon if needed and asks it to check all accounts.
	imap_test_tool quit
		Asks the mail_daemon to quit.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <MailDaemon.h>
#include <MailSettings.h>
#include <crypt.h>


static int
create_account(const char* name, const char* server, int32 port,
	const char* destination)
{
	BMailAccountSettings account;
	account.SetName(name);
	account.SetRealName("Test");
	account.SetReturnAddress("user@example.invalid");
	if (!account.SetInboundAddOn("IMAP")) {
		fprintf(stderr, "no IMAP add-on\n");
		return 1;
	}
	account.SetInboundEnabled(true);
	account.SetOutboundEnabled(false);

	BMailProtocolSettings& inbound = account.InboundSettings();
	inbound.SetString("server", server);
	inbound.SetInt32("port", port);
	inbound.SetInt32("flavor", 0);
	inbound.SetString("username", "user");
	inbound.SetString("destination", destination);
	inbound.SetBool("idle", false);
	set_passwd(&inbound, "cpasswd", "secret");

	status_t status = account.Save();
	printf("account %" B_PRId32 " saved: %s\n", account.AccountID(),
		strerror(status));
	return status == B_OK ? 0 : 1;
}


static int
remove_accounts(const char* name)
{
	BMailAccounts accounts;
	for (int32 i = accounts.CountAccounts() - 1; i >= 0; i--) {
		BMailAccountSettings* account = accounts.AccountAt(i);
		if (strcmp(account->Name(), name) == 0) {
			printf("removing account %" B_PRId32 "\n", account->AccountID());
			account->Delete();
		}
	}
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc == 6 && strcmp(argv[1], "account") == 0)
		return create_account(argv[2], argv[3], atoi(argv[4]), argv[5]);
	if (argc == 3 && strcmp(argv[1], "remove") == 0)
		return remove_accounts(argv[2]);

	if (argc == 2 && strcmp(argv[1], "check") == 0) {
		BMailDaemon daemon;
		if (!daemon.IsRunning()) {
			status_t status = daemon.Launch();
			printf("launch mail_daemon: %s\n", strerror(status));
			snooze(2000000);
		}
		status_t status = daemon.CheckMail();
		printf("check mail: %s\n", strerror(status));
		return status == B_OK ? 0 : 1;
	}
	if (argc == 2 && strcmp(argv[1], "quit") == 0) {
		status_t status = BMailDaemon().Quit();
		printf("quit mail_daemon: %s\n", strerror(status));
		return 0;
	}

	fprintf(stderr, "usage: see the comment in %s\n", __FILE__);
	return 2;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Helper for match_header_filter_test.sh.

	pop3_filter_tool account <name> <server> <port> <destination>
		<field> <pattern> move <folder>
	pop3_filter_tool account <name> <server> <port> <destination>
		<field> <pattern> flags <flags>
		Creates an enabled POP3 account without SSL, user "user", that keeps
		the mails on the server, with one "Match Header" filter: if header
		<field> matches <pattern>, move the mail to <folder>, or set its
		MAIL:filter_flags to <flags>. The filter add-on is the system's
		MatchHeader, or the file named by $MATCH_HEADER_ADDON.
	pop3_filter_tool remove <name>
		Deletes the accounts of that name.
	pop3_filter_tool check
		Launches the mail_daemon if needed and asks it to check all accounts.
	pop3_filter_tool quit
		Asks the mail_daemon to quit.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Entry.h>
#include <FindDirectory.h>
#include <MailDaemon.h>
#include <MailSettings.h>
#include <Path.h>
#include <crypt.h>


// from MatchHeaderSettings.h
enum {
	ACTION_MOVE_TO = 0,
	ACTION_SET_FLAGS_TO = 1
};


static int
create_account(int argc, char** argv)
{
	const char* name = argv[2];
	bool move = strcmp(argv[8], "move") == 0;
	if (!move && strcmp(argv[8], "flags") != 0) {
		fprintf(stderr, "action must be \"move\" or \"flags\"\n");
		return 2;
	}

	BMailAccountSettings account;
	account.SetName(name);
	account.SetRealName("Test");
	account.SetReturnAddress("user@example.invalid");
	if (!account.SetInboundAddOn("POP3")) {
		fprintf(stderr, "no POP3 add-on\n");
		return 1;
	}
	account.SetInboundEnabled(true);
	account.SetOutboundEnabled(false);

	BMailProtocolSettings& inbound = account.InboundSettings();
	inbound.SetString("server", argv[3]);
	inbound.SetInt32("port", atoi(argv[4]));
	inbound.SetInt32("flavor", 0);
	inbound.SetInt32("auth_method", 0);
	inbound.SetString("username", "user");
	inbound.SetString("destination", argv[5]);
	inbound.SetBool("leave_mail_on_server", true);
	set_passwd(&inbound, "cpasswd", "secret");

	BPath addOn;
	if (getenv("MATCH_HEADER_ADDON") != NULL)
		addOn.SetTo(getenv("MATCH_HEADER_ADDON"));
	else if (find_directory(B_SYSTEM_ADDONS_DIRECTORY, &addOn) != B_OK
		|| addOn.Append("mail_daemon/inbound_filters/MatchHeader") != B_OK) {
		fprintf(stderr, "no add-ons directory\n");
		return 1;
	}
	entry_ref ref;
	if (get_ref_for_path(addOn.Path(), &ref) != B_OK) {
		fprintf(stderr, "no MatchHeader filter\n");
		return 1;
	}
	int32 index = inbound.AddFilterSettings(&ref);
	BMailAddOnSettings* filter = inbound.FilterSettingsAt(index);
	if (filter == NULL) {
		fprintf(stderr, "could not add the filter\n");
		return 1;
	}
	filter->SetInt32("action", move ? ACTION_MOVE_TO : ACTION_SET_FLAGS_TO);
	filter->SetString("attribute", argv[6]);
	filter->SetString("regex", argv[7]);
	if (move)
		filter->SetString("move target", argv[9]);
	else
		filter->SetString("set flags", argv[9]);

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
	if (argc == 10 && strcmp(argv[1], "account") == 0)
		return create_account(argc, argv);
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

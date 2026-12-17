/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Drives the mail_daemon for the mail tests in this directory, without the
	E-mail preferences or Mail.

	mail_test_tool account <name> <IMAP|POP3|-> <server> <port> <destination>
			[key=value ...]
		Creates an account, user "user", password "secret". Inbound is
		disabled with "-". Keys (all optional):
			ssl=0|1         inbound SSL ("flavor")
			delete=0|1      delete remote mail when local mail is deleted
			                (POP3: also after download, as "leave_mail_on_server=0")
			leave=0|1       POP3: leave mail on the server
			limit=N         partial download limit in bytes
			idle=0|1        IMAP idle mode
			connections=N   IMAP "max connections"
			smtp=host:port  enable outbound SMTP to that server
			smtpauth=N      0 none, 1 ESMTP, 2 POP3 before SMTP
			smtpssl=0|1     SMTP over SSL
	mail_test_tool remove <name>
		Deletes the accounts of that name.
	Account changes are sent to a running mail_daemon, as the E-mail
	preferences do.
	mail_test_tool list
		Prints the accounts and their settings.
	mail_test_tool check [name]
		Launches the mail_daemon if needed and asks it to check one or all
		accounts.
	mail_test_tool send <account> <to> <subject> <body>
		Queues a message on the account and asks the mail_daemon to send it.
	mail_test_tool settings [statuswindow=N] [autostart=0|1] [interval=S]
		Changes the global mail settings, and tells a running mail_daemon,
		as the E-mail preferences do.
	mail_test_tool quit
		Asks the mail_daemon to quit.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <MailDaemon.h>
#include <MailPrivate.h>
#include <MailMessage.h>
#include <MailSettings.h>
#include <Messenger.h>
#include <String.h>
#include <crypt.h>


static BMailAccountSettings*
find_account(BMailAccounts& accounts, const char* name)
{
	for (int32 i = 0; i < accounts.CountAccounts(); i++) {
		BMailAccountSettings* account = accounts.AccountAt(i);
		if (strcmp(account->Name(), name) == 0)
			return account;
	}
	return NULL;
}


/*!	Tells a running mail_daemon that an account changed, as the E-mail
	preferences do.
*/
static void
notify_account_changed(int32 id)
{
	BMessenger daemon(B_MAIL_DAEMON_SIGNATURE);
	if (!daemon.IsValid())
		return;
	BMessage message(BPrivate::kMsgAccountsChanged);
	message.AddInt32("account", id);
	daemon.SendMessage(&message);
}


static int
create_account(int argc, char** argv)
{
	const char* name = argv[2];
	const char* protocol = argv[3];
	const char* server = argv[4];
	int32 port = atoi(argv[5]);
	const char* destination = argv[6];

	BMailAccountSettings account;
	account.SetName(name);
	account.SetRealName("Test");
	account.SetReturnAddress("user@example.invalid");

	bool inbound = strcmp(protocol, "-") != 0;
	if (inbound && !account.SetInboundAddOn(protocol)) {
		fprintf(stderr, "no %s add-on\n", protocol);
		return 1;
	}
	account.SetInboundEnabled(inbound);
	account.SetOutboundEnabled(false);

	BMailProtocolSettings& in = account.InboundSettings();
	if (inbound) {
		in.SetString("server", server);
		in.SetInt32("port", port);
		in.SetInt32("flavor", 0);
		in.SetString("username", "user");
		in.SetString("destination", destination);
		in.SetInt32("auth_method", 0);
		in.SetBool("idle", false);
		in.SetBool("leave_mail_on_server", true);
		in.SetBool("delete_remote_when_local", false);
		set_passwd(&in, "cpasswd", "secret");
	}

	BMailProtocolSettings& out = account.OutboundSettings();
	for (int i = 7; i < argc; i++) {
		BString arg(argv[i]);
		int32 equal = arg.FindFirst('=');
		if (equal < 0) {
			fprintf(stderr, "bad option %s\n", argv[i]);
			return 2;
		}
		BString key, value;
		arg.CopyInto(key, 0, equal);
		arg.CopyInto(value, equal + 1, arg.Length() - equal - 1);
		int32 number = atoi(value.String());

		if (key == "ssl")
			in.SetInt32("flavor", number);
		else if (key == "delete")
			in.SetBool("delete_remote_when_local", number != 0);
		else if (key == "leave")
			in.SetBool("leave_mail_on_server", number != 0);
		else if (key == "limit")
			in.SetInt32("partial_download_limit", number);
		else if (key == "idle")
			in.SetBool("idle", number != 0);
		else if (key == "connections")
			in.SetInt32("max connections", number);
		else if (key == "smtp") {
			if (!account.SetOutboundAddOn("SMTP")) {
				fprintf(stderr, "no SMTP add-on\n");
				return 1;
			}
			account.SetOutboundEnabled(true);
			int32 colon = value.FindLast(':');
			BString host = value;
			int32 smtpPort = 0;
			if (colon > 0) {
				host.Truncate(colon);
				smtpPort = atoi(value.String() + colon + 1);
			}
			out.SetString("server", host);
			out.SetInt32("port", smtpPort);
			if (!out.HasInt32("flavor"))
				out.SetInt32("flavor", 0);
			if (!out.HasInt32("auth_method"))
				out.SetInt32("auth_method", 0);
			out.SetString("username", "user");
			set_passwd(&out, "cpasswd", "secret");
		} else if (key == "smtpauth")
			out.SetInt32("auth_method", number);
		else if (key == "smtpssl")
			out.SetInt32("flavor", number);
		else {
			fprintf(stderr, "unknown option %s\n", key.String());
			return 2;
		}
	}

	status_t status = account.Save();
	printf("account %" B_PRId32 " saved: %s\n", account.AccountID(),
		strerror(status));
	if (status != B_OK)
		return 1;
	notify_account_changed(account.AccountID());
	return 0;
}


static int
remove_accounts(const char* name)
{
	BMailAccounts accounts;
	for (int32 i = accounts.CountAccounts() - 1; i >= 0; i--) {
		BMailAccountSettings* account = accounts.AccountAt(i);
		if (strcmp(account->Name(), name) == 0) {
			int32 id = account->AccountID();
			printf("removing account %" B_PRId32 "\n", id);
			account->Delete();
			notify_account_changed(id);
		}
	}
	return 0;
}


static int
list_accounts()
{
	BMailAccounts accounts;
	for (int32 i = 0; i < accounts.CountAccounts(); i++) {
		BMailAccountSettings* account = accounts.AccountAt(i);
		printf("account %" B_PRId32 " \"%s\" inbound %s (%s) outbound %s (%s)\n",
			account->AccountID(), account->Name(),
			account->IsInboundEnabled() ? "on" : "off",
			account->InboundAddOnRef().name,
			account->IsOutboundEnabled() ? "on" : "off",
			account->OutboundAddOnRef().name);
		account->InboundSettings().PrintToStream();
		account->OutboundSettings().PrintToStream();
	}
	return 0;
}


static int
check_mail(const char* name)
{
	int32 id = -1;
	if (name != NULL) {
		BMailAccounts accounts;
		BMailAccountSettings* account = find_account(accounts, name);
		if (account == NULL) {
			fprintf(stderr, "no account %s\n", name);
			return 1;
		}
		id = account->AccountID();
	}

	BMailDaemon daemon;
	if (!daemon.IsRunning()) {
		status_t status = daemon.Launch();
		printf("launch mail_daemon: %s\n", strerror(status));
		snooze(2000000);
	}
	status_t status = daemon.CheckMail(id);
	printf("check mail: %s\n", strerror(status));
	return status == B_OK ? 0 : 1;
}


static int
send_mail(const char* name, const char* to, const char* subject,
	const char* body)
{
	BMailAccounts accounts;
	BMailAccountSettings* account = find_account(accounts, name);
	if (account == NULL) {
		fprintf(stderr, "no account %s\n", name);
		return 1;
	}

	BMailDaemon daemon;
	if (!daemon.IsRunning()) {
		status_t status = daemon.Launch();
		printf("launch mail_daemon: %s\n", strerror(status));
		snooze(2000000);
	}

	BEmailMessage message;
	message.SetTo(to);
	message.SetSubject(subject);
	message.SetBodyTextTo(body);
	message.SendViaAccount(account->AccountID());
	status_t status = message.Send(true);
	printf("send: %s\n", strerror(status));
	return status == B_OK ? 0 : 1;
}


static int
change_settings(int argc, char** argv)
{
	BMailSettings settings;
	for (int i = 2; i < argc; i++) {
		BString arg(argv[i]);
		int32 equal = arg.FindFirst('=');
		if (equal < 0)
			return 2;
		BString key;
		arg.CopyInto(key, 0, equal);
		int32 value = atoi(argv[i] + equal + 1);
		if (key == "statuswindow")
			settings.SetShowStatusWindow(value);
		else if (key == "autostart")
			settings.SetDaemonAutoStarts(value != 0);
		else if (key == "interval")
			settings.SetAutoCheckInterval((bigtime_t)value * 1000000);
		else {
			fprintf(stderr, "unknown setting %s\n", key.String());
			return 2;
		}
	}
	status_t status = settings.Save();
	printf("settings saved: %s\n", strerror(status));
	if (status != B_OK)
		return 1;

	BMessenger daemon(B_MAIL_DAEMON_SIGNATURE);
	if (daemon.IsValid()) {
		status = daemon.SendMessage(BPrivate::kMsgSettingsUpdated);
		printf("mail_daemon told: %s\n", strerror(status));
	}
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc >= 7 && strcmp(argv[1], "account") == 0)
		return create_account(argc, argv);
	if (argc == 3 && strcmp(argv[1], "remove") == 0)
		return remove_accounts(argv[2]);
	if (argc == 2 && strcmp(argv[1], "list") == 0)
		return list_accounts();
	if ((argc == 2 || argc == 3) && strcmp(argv[1], "check") == 0)
		return check_mail(argc == 3 ? argv[2] : NULL);
	if (argc == 6 && strcmp(argv[1], "send") == 0)
		return send_mail(argv[2], argv[3], argv[4], argv[5]);
	if (argc >= 2 && strcmp(argv[1], "settings") == 0)
		return change_settings(argc, argv);
	if (argc == 2 && strcmp(argv[1], "quit") == 0) {
		status_t status = BMailDaemon().Quit();
		printf("quit mail_daemon: %s\n", strerror(status));
		return 0;
	}

	fprintf(stderr, "usage: see the comment in %s\n", __FILE__);
	return 2;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	A mail account that has an inbound add-on but no outbound one (or the
	other way around) must save and load again. BMailAddOnSettings::Save()
	passed the NULL path of the missing add-on to strstr() and crashed.

	The test saves such an account to the user's mail settings, loads it
	back, checks it, and deletes it again.
*/


#include <stdio.h>
#include <string.h>

#include <Entry.h>
#include <MailSettings.h>


int
main()
{
	BMailAccountSettings account;
	account.SetName("account_without_addon_test");
	if (!account.SetInboundAddOn("POP3")) {
		printf("SKIP: no POP3 add-on\n");
		return 0;
	}
	account.SetOutboundEnabled(false);
	account.InboundSettings().SetString("server", "127.0.0.1");

	status_t status = account.Save();
	if (status != B_OK) {
		printf("FAIL: Save(): %s\n", strerror(status));
		return 1;
	}

	BMailAccountSettings loaded(account.AccountFile());
	int failures = 0;
	if (loaded.InitCheck() != B_OK) {
		printf("FAIL: loading the account: %s\n",
			strerror(loaded.InitCheck()));
		failures++;
	} else {
		if (strcmp(loaded.Name(), "account_without_addon_test") != 0) {
			printf("FAIL: the name came back as \"%s\"\n", loaded.Name());
			failures++;
		}
		if (!loaded.HasInbound()) {
			printf("FAIL: the inbound add-on was lost\n");
			failures++;
		}
		if (loaded.HasOutbound()) {
			printf("FAIL: an outbound add-on appeared\n");
			failures++;
		}
		const char* server = loaded.InboundSettings().FindString("server");
		if (server == NULL || strcmp(server, "127.0.0.1") != 0) {
			printf("FAIL: the inbound server came back as %s\n",
				server != NULL ? server : "(none)");
			failures++;
		}
	}

	account.Delete();
	if (failures == 0)
		printf("PASS: the account without an outbound add-on was saved and "
			"loaded\n");
	return failures == 0 ? 0 : 1;
}

/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Helper for empty_rule_test.sh.

	mime_rule_tool install <type> <rule>
		Installs <type> in the MIME database with the sniffer rule <rule>.
	mime_rule_tool rule <type>
		Prints the sniffer rule of <type> (nothing if it has none).
	mime_rule_tool delete <type>
		Removes <type> from the MIME database.
*/


#include <stdio.h>
#include <string.h>

#include <MimeType.h>
#include <String.h>


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: see the comment in %s\n", __FILE__);
		return 2;
	}

	BMimeType type(argv[2]);
	if (type.InitCheck() != B_OK) {
		fprintf(stderr, "invalid type %s\n", argv[2]);
		return 2;
	}

	if (argc == 4 && strcmp(argv[1], "install") == 0) {
		if (!type.IsInstalled()) {
			status_t status = type.Install();
			if (status != B_OK) {
				fprintf(stderr, "install: %s\n", strerror(status));
				return 1;
			}
		}
		status_t status = type.SetSnifferRule(argv[3]);
		if (status != B_OK) {
			fprintf(stderr, "set rule: %s\n", strerror(status));
			return 1;
		}
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "rule") == 0) {
		BString rule;
		if (type.GetSnifferRule(&rule) == B_OK)
			printf("%s\n", rule.String());
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "delete") == 0)
		return type.Delete() == B_OK ? 0 : 1;

	fprintf(stderr, "usage: see the comment in %s\n", __FILE__);
	return 2;
}

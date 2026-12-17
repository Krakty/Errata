/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * The image has the unprivileged user "nobody" and group "nogroup" (65534),
 * and a process can drop its privileges to them.
 */


#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


int
main()
{
	int failures = 0;

	struct passwd* user = getpwnam("nobody");
	int ok = user != NULL && user->pw_uid == 65534 && user->pw_gid == 65534;
	printf("%s: user nobody (65534:65534)\n", ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;

	user = getpwuid(65534);
	ok = user != NULL && strcmp(user->pw_name, "nobody") == 0;
	printf("%s: uid 65534 is nobody\n", ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;

	struct group* group = getgrnam("nogroup");
	ok = group != NULL && group->gr_gid == 65534;
	printf("%s: group nogroup (65534)\n", ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;

	if (geteuid() == 0) {
		pid_t child = fork();
		if (child == 0) {
			if (setgid(65534) != 0 || setuid(65534) != 0)
				_exit(1);
			// with the privileges dropped, getting them back must fail
			_exit(setuid(0) == 0 ? 2 : 0);
		}
		int status;
		waitpid(child, &status, 0);
		ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
		printf("%s: a process can drop its privileges to nobody\n",
			ok ? "PASS" : "FAIL");
		if (!ok)
			failures++;
	}

	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}

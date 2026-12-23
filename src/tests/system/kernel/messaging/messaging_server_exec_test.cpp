/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The kernel gives the areas of its messaging service to the team that
	registered as the server only. exec() keeps the ID of a team: a
	program that the server has turned into must not get them.

	Only the registrar can register with the real service. This program
	does it with a service of the kernel's unit tests (the suite
	messaging_server of the kernel_unit_tests driver, which has to be
	installed): it has the kernel make its team the server of that
	service, replaces itself by exec(), and has the kernel check, as the
	same team, that it is not taken for the server anymore. The results
	are printed by the kernel, to the serial line and the syslog; this
	program only tells whether both steps ran in one team.

	Usage: messaging_server_exec_test
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static const char* const kDevice = "/dev/kernel_unit_tests";


static int
run_unit_test(const char* command)
{
	int fd = open(kDevice, O_WRONLY);
	if (fd < 0) {
		printf("FAIL: can't open %s: %s\n", kDevice, strerror(errno));
		return -1;
	}

	ssize_t written = write(fd, command, strlen(command));
	close(fd);
	if (written < 0) {
		printf("FAIL: \"%s\": %s\n", command, strerror(errno));
		return -1;
	}
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--after-exec") == 0) {
		// the program the server has turned into
		if (atoi(argv[2]) != (int)getpid()) {
			printf("FAIL: team %d after exec(), %s before\n", (int)getpid(),
				argv[2]);
			return 1;
		}
		if (run_unit_test("run messaging_server::AfterExec") != 0)
			return 1;
		printf("team %d ran messaging_server::Register, exec() and "
			"messaging_server::AfterExec: see the kernel's output\n",
			(int)getpid());
		return 0;
	}

	if (run_unit_test("run messaging_server::Register") != 0)
		return 1;

	char team[16];
	snprintf(team, sizeof(team), "%d", (int)getpid());
	execl(argv[0], argv[0], "--after-exec", team, (char*)NULL);
	printf("FAIL: exec %s: %s\n", argv[0], strerror(errno));
	return 1;
}

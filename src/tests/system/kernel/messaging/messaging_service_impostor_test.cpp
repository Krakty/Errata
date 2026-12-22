/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a job of the system launch_daemon can't pass itself off
	as the registrar, and register the kernel messaging service (through
	which the kernel delivers every node monitor and system notification),
	by giving itself the registrar's argv[0].

	The impostor is a launch_daemon job (from a launch file in the
	writable /boot/system/settings/launch) that exec()s itself with
	argv[0] "/boot/system/servers/registrar", and then keeps trying to
	register. The test kills the registrar so that the service is free,
	and checks that the impostor was refused throughout, and that the
	restarted registrar has the service again.

	Kills the registrar: run it in a test system only.
	Usage:
		messaging_service_impostor_test --install	(then reboot)
		messaging_service_impostor_test
		messaging_service_impostor_test --uninstall
*/


#include <Message.h>
#include <OS.h>

#include <syscalls.h>
#include <system_info.h>

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>


static const char* kLaunchFile
	= "/boot/system/settings/launch/renkuos-messaging-impostor-test";
static const char* kStatusFile = "/boot/home/laneD-impostor-status.txt";
static const char* kRegistrarPath = "/boot/system/servers/registrar";


static team_id
find_team(const char* name, team_id except = -1)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (info.team != except && strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


static void
write_status(const char* format, ...)
{
	char buffer[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);

	char temp[PATH_MAX];
	snprintf(temp, sizeof(temp), "%s.tmp", kStatusFile);
	FILE* file = fopen(temp, "w");
	if (file == NULL)
		return;
	fputs(buffer, file);
	fclose(file);
	rename(temp, kStatusFile);
}


static int
run_impostor()
{
	team_info self;
	get_team_info(B_CURRENT_TEAM, &self);
	team_info parent;
	if (get_team_info(getppid(), &parent) != B_OK)
		parent.args[0] = '\0';

	sem_id lockSem = create_sem(1, "impostor lock");
	sem_id counterSem = create_sem(0, "impostor counter");

	int32 refused = 0;
	bigtime_t lastWrite = 0;
	while (true) {
		area_id area = _kern_register_messaging_service(lockSem, counterSem);
		if (area >= 0) {
			_kern_unregister_messaging_service();
			write_status("REGISTERED after %d refusals\nargv0: %s\n"
				"kernel args: %s\nparent: %s\n", (int)refused, kRegistrarPath,
				self.args, parent.args);
			return 1;
		}
		refused++;
		if (system_time() - lastWrite > 100000) {
			write_status("refused %d\nkernel args: %s\nparent: %s\n",
				(int)refused, self.args, parent.args);
			lastWrite = system_time();
		}
		snooze(500);
	}
}


static int
install(const char* self)
{
	char path[PATH_MAX];
	if (realpath(self, path) == NULL) {
		printf("cannot resolve %s\n", self);
		return 1;
	}
	mkdir("/boot/system/settings/launch", 0755);
	FILE* file = fopen(kLaunchFile, "w");
	if (file == NULL) {
		printf("cannot write %s: %s\n", kLaunchFile, strerror(errno));
		return 1;
	}
	fprintf(file, "job x-vnd.renkuos-messaging-impostor-test {\n"
		"\tlaunch %s --impostor\n"
		"}\n", path);
	fclose(file);
	unlink(kStatusFile);
	return 0;
}


static int
uninstall()
{
	unlink(kLaunchFile);
	team_id impostor;
	while ((impostor = find_team("messaging_service_impostor_test --impostor"))
			>= 0) {
		kill(impostor, SIGKILL);
		snooze(100000);
	}
	return 0;
}


static bool
read_status(char* buffer, size_t size)
{
	FILE* file = fopen(kStatusFile, "r");
	if (file == NULL)
		return false;
	size_t bytes = fread(buffer, 1, size - 1, file);
	buffer[bytes] = '\0';
	fclose(file);
	return true;
}


static int
run_test()
{
	int failures = 0;
	char status[1024];

	// the impostor must run, as a child of the launch_daemon
	bigtime_t start = system_time();
	while (!read_status(status, sizeof(status))
		&& system_time() - start < 20000000) {
		snooze(200000);
	}
	if (!read_status(status, sizeof(status))) {
		printf("FAIL: the impostor job doesn't run (install, then reboot)\n");
		return 1;
	}
	printf("impostor before:\n%s", status);
	if (strstr(status, "parent: /boot/system/servers/launch_daemon") == NULL) {
		printf("FAIL: the impostor is not a child of the launch_daemon\n");
		return 1;
	}
	int refusedBefore = 0;
	sscanf(status, "refused %d", &refusedBefore);

	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}

	// free the service, and give the impostor time to try
	kill(registrar, SIGKILL);
	printf("killed the registrar (team %d)\n", (int)registrar);
	team_id restarted = -1;
	start = system_time();
	while (system_time() - start < 30000000) {
		restarted = find_team("servers/registrar", registrar);
		if (restarted >= 0)
			break;
		snooze(100000);
	}
	snooze(2000000);

	read_status(status, sizeof(status));
	printf("impostor after:\n%s", status);
	int refusedAfter = 0;
	sscanf(status, "refused %d", &refusedAfter);
	if (strncmp(status, "REGISTERED", 10) == 0) {
		printf("FAIL: the impostor registered the messaging service\n");
		failures++;
	} else if (refusedAfter <= refusedBefore) {
		printf("FAIL: the impostor stopped trying\n");
		failures++;
	} else {
		printf("ok: the impostor was refused %d more times\n",
			refusedAfter - refusedBefore);
	}

	if (restarted < 0) {
		printf("FAIL: the registrar was not restarted\n");
		return 1;
	}

	// the restarted registrar must have the service
	port_id port = create_port(10, "notifications");
	__start_watching_system(-1, B_WATCH_SYSTEM_TEAM_CREATION, port, -1);
	const char* args[] = { "/bin/true", NULL };
	thread_id thread = load_image(1, args, (const char**)environ);
	if (thread >= 0) {
		resume_thread(thread);
		status_t exitStatus;
		wait_for_thread(thread, &exitStatus);
	}
	char buffer[1024];
	int32 code;
	ssize_t size = read_port_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 5000000);
	__stop_watching_system(-1, B_WATCH_SYSTEM_TEAM_CREATION, port, -1);
	BMessage message;
	if (size < 0 || message.Unflatten(buffer) != B_OK) {
		printf("FAIL: the restarted registrar (team %d) does not deliver "
			"kernel notifications\n", (int)restarted);
		failures++;
	} else
		printf("ok: the restarted registrar delivers kernel notifications\n");

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1 && strcmp(argv[1], "--install") == 0)
		return install(argv[0]);
	if (argc > 1 && strcmp(argv[1], "--uninstall") == 0)
		return uninstall();
	if (argc > 1 && strcmp(argv[1], "--impostor") == 0) {
		// exec() ourselves under the registrar's name
		char self[PATH_MAX];
		if (realpath(argv[0], self) == NULL)
			return 1;
		char* const args[] = { (char*)kRegistrarPath,
			(char*)"--impostor-run", NULL };
		execv(self, args);
		return 1;
	}
	if (argc > 1 && strcmp(argv[1], "--impostor-run") == 0)
		return run_impostor();

	return run_test();
}

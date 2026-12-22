/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that only the registrar can register the kernel messaging
	service, through which the kernel delivers node monitor and system
	notifications to everyone.

	1. While the registrar runs, another team's registration is refused.
	2. Right after the registrar dies, and until the launch_daemon has
	   restarted it, another team's registration is refused as well (the
	   kernel used to accept any team then, which could take over all
	   kernel notifications).
	3. The restarted registrar has the service again: a team creation
	   notification arrives.

	Kills the registrar: run it in a test system only.
	Usage: messaging_service_takeover_test
*/


#include <Message.h>
#include <OS.h>

#include <syscalls.h>
#include <system_info.h>

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


static team_id
find_team(const char* name)
{
	team_info info;
	int32 cookie = 0;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, name) != NULL)
			return info.team;
	}
	return -1;
}


static bool
try_register(sem_id lockSem, sem_id counterSem)
{
	area_id area = _kern_register_messaging_service(lockSem, counterSem);
	if (area < 0)
		return false;

	// we got it: give it back, so that the system keeps working
	_kern_unregister_messaging_service();
	return true;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int failures = 0;

	sem_id lockSem = create_sem(1, "takeover lock");
	sem_id counterSem = create_sem(0, "takeover counter");

	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}

	if (try_register(lockSem, counterSem)) {
		printf("FAIL: registered while the registrar runs\n");
		failures++;
	} else
		printf("ok: refused while the registrar runs\n");

	// kill the registrar and try to take over until it is back
	kill(registrar, SIGKILL);
	bigtime_t start = system_time();
	int32 attempts = 0;
	bool tookOver = false;
	while (system_time() - start < 3000000 && !tookOver) {
		tookOver = try_register(lockSem, counterSem);
		attempts++;
	}
	if (tookOver) {
		printf("FAIL: registered after the registrar died (attempt %d, "
			"%.3f s)\n", (int)attempts, (system_time() - start) / 1000000.0);
		failures++;
	} else {
		printf("ok: refused %d times in 3 s after the registrar died\n",
			(int)attempts);
	}

	// the restarted registrar must have the service
	team_id restarted = -1;
	while (system_time() - start < 30000000) {
		restarted = find_team("servers/registrar");
		if (restarted >= 0 && restarted != registrar)
			break;
		restarted = -1;
		snooze(100000);
	}
	if (restarted < 0) {
		printf("FAIL: the registrar was not restarted\n");
		return 1;
	}
	snooze(2000000);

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

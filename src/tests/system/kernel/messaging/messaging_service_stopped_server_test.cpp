/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the kernel does not queue notifications without limit for a
	registrar that runs but does not fetch them.

	The kernel hands node monitor and system notifications to the registrar
	through areas of locked memory, and adds another area whenever the last
	one is full. For the time without a registrar there is a limit to that,
	but for a registrar that is stopped (or hangs) there was none.

	The test watches a directory, stops the registrar with SIGSTOP, and
	creates and removes a file in the directory until far more notifications
	were caused than the kernel is to keep. The number of the kernel's
	"messaging" areas must stay within the limit. After the registrar was
	continued, notifications that were queued must arrive, in the order
	they were caused, those from after the limit was reached not at all,
	and new ones as before.

	Stops the registrar for a while: run it in a test system only. A child
	continues the registrar after three minutes whatever happens.
	Usage: messaging_service_stopped_server_test [--rounds <count>]
*/


#include <Message.h>
#include <NodeMonitor.h>
#include <OS.h>

#include <syscalls.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


// the kernel's limit, kMaxAreasWithServer in its MessagingService.cpp
static const int32 kMaxAreas = 1024;

static port_id sPort;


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


static int32
count_messaging_areas()
{
	team_info info;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &info) == B_OK) {
		if (strcmp(info.args, "kernel_team") != 0)
			continue;

		int32 count = 0;
		area_info areaInfo;
		ssize_t cookie = 0;
		while (get_next_area_info(info.team, &cookie, &areaInfo) == B_OK) {
			if (strcmp(areaInfo.name, "messaging") == 0)
				count++;
		}
		return count;
	}
	return -1;
}


/*!	Reads the notifications until none comes for \a idleTimeout, and counts
	the creations of entries "<prefix>-<index>...", which must come with
	increasing indices.
*/
static int32
collect(const char* prefix, bigtime_t idleTimeout, bool& inOrder,
	int32& lastIndex)
{
	size_t prefixLength = strlen(prefix);
	int32 created = 0;
	inOrder = true;
	lastIndex = -1;

	while (true) {
		ssize_t size = port_buffer_size_etc(sPort, B_RELATIVE_TIMEOUT,
			idleTimeout);
		if (size < 0)
			break;

		char* buffer = (char*)malloc(size);
		int32 code;
		size = read_port_etc(sPort, &code, buffer, size, B_RELATIVE_TIMEOUT,
			0);
		BMessage message;
		if (size >= 0 && message.Unflatten(buffer) == B_OK
			&& message.what == B_NODE_MONITOR
			&& message.GetInt32("opcode", -1) == B_ENTRY_CREATED) {
			const char* name = message.GetString("name", "");
			if (strncmp(name, prefix, prefixLength) == 0
				&& name[prefixLength] == '-') {
				int32 index = atoi(name + prefixLength + 1);
				// (The registrar keeps no more than 10000 messages for a
				// port that is full, and drops the oldest: some are
				// missing in between, but none may come out of order.)
				if (index <= lastIndex && inOrder) {
					printf("creation %d was delivered after %d\n",
						(int)index, (int)lastIndex);
					inOrder = false;
				}
				lastIndex = index;
				created++;
			}
		}
		free(buffer);
	}

	return created;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	// One round causes two notifications of some 350 bytes each: the
	// default is about twice of what fits into the limit.
	int32 rounds = 48000;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc)
			rounds = atoi(argv[++i]);
		else {
			fprintf(stderr, "usage: %s [--rounds <count>]\n", argv[0]);
			return 2;
		}
	}

	int failures = 0;

	char directory[B_PATH_NAME_LENGTH];
	snprintf(directory, sizeof(directory), "/boot/home/stopped-server-test-%d",
		(int)getpid());
	mkdir(directory, 0755);
	struct stat st;
	if (stat(directory, &st) != 0) {
		printf("FAIL: cannot create %s: %s\n", directory, strerror(errno));
		return 1;
	}
	sPort = create_port(100, "stopped server notifications");
	status_t status = _kern_start_watching(st.st_dev, st.st_ino,
		B_WATCH_DIRECTORY, sPort, 1);
	if (status != B_OK) {
		printf("FAIL: cannot watch the directory: %s\n", strerror(status));
		return 1;
	}

	static char padding[201];
	memset(padding, 'x', sizeof(padding) - 1);
	char path[B_PATH_NAME_LENGTH + 300];

	// with the registrar running, notifications arrive
	snprintf(path, sizeof(path), "%s/live-0", directory);
	close(open(path, O_WRONLY | O_CREAT, 0644));
	unlink(path);
	bool inOrder;
	int32 lastIndex;
	if (collect("live", 3000000, inOrder, lastIndex) != 1) {
		printf("FAIL: no notification with the registrar running\n");
		return 1;
	}
	printf("ok: notifications arrive with the registrar running\n");

	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}

	// Whatever happens to us, the registrar is continued. Were it stopped
	// while it has an area locked, we would wait for it in the kernel.
	pid_t guard = fork();
	if (guard == 0) {
		snooze(180000000);
		kill(registrar, SIGCONT);
		_exit(0);
	}

	int32 areasBefore = count_messaging_areas();
	snooze(500000);
	kill(registrar, SIGSTOP);
	snooze(100000);
	bigtime_t stopped = system_time();

	int32 maxAreas = 0;
	int32 areasAtHalf = 0;
	for (int32 i = 0; i < rounds; i++) {
		snprintf(path, sizeof(path), "%s/stopped-%d%s", directory, (int)i,
			padding);
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0) {
			printf("FAIL: cannot create entry %d: %s\n", (int)i,
				strerror(errno));
			failures++;
			break;
		}
		close(fd);
		unlink(path);

		if ((i % 1000) == 999 || i == rounds - 1) {
			int32 areas = count_messaging_areas();
			if (areas > maxAreas)
				maxAreas = areas;
			if (i < rounds / 2)
				areasAtHalf = areas;
		}
	}
	bigtime_t duration = system_time() - stopped;

	printf("%d files created and removed in %.3f s with the registrar "
		"stopped: the kernel had %d messaging areas before, %d after half "
		"of them, at most %d\n", (int)rounds, duration / 1000000.0,
		(int)areasBefore, (int)areasAtHalf, (int)maxAreas);

	// one more area than the limit: a discarded one may be around
	if (maxAreas < 0) {
		printf("FAIL: cannot count the kernel's areas\n");
		failures++;
	} else if (maxAreas > kMaxAreas + 1) {
		printf("FAIL: the kernel queued notifications in %d areas (%d KiB "
			"of locked memory) for a registrar that does not fetch them, "
			"the limit is %d\n", (int)maxAreas,
			(int)(maxAreas * 4 * B_PAGE_SIZE / 1024), (int)kMaxAreas);
		failures++;
	} else {
		printf("ok: the kernel kept to its limit of %d areas\n",
			(int)kMaxAreas);
	}

	kill(registrar, SIGCONT);
	kill(guard, SIGKILL);
	waitpid(guard, NULL, 0);

	int32 created = collect("stopped", 10000000, inOrder, lastIndex);
	printf("received %d of %d creations%s, the last one is number %d\n",
		(int)created, (int)rounds, inOrder ? " in order" : ", not in order",
		(int)lastIndex);
	if (created <= 0 || !inOrder) {
		printf("FAIL: the notifications that were queued did not arrive in "
			"order\n");
		failures++;
	} else if (maxAreas <= kMaxAreas + 1 && created >= rounds) {
		printf("FAIL: all notifications arrived: the limit was not "
			"reached, nothing was tested (use more --rounds)\n");
		failures++;
	} else if (created < rounds) {
		printf("ok: %d creations were delivered in order, up to number %d, "
			"the others were dropped\n", (int)created, (int)lastIndex);
	}

	// new notifications arrive as before
	snprintf(path, sizeof(path), "%s/after-0", directory);
	close(open(path, O_WRONLY | O_CREAT, 0644));
	unlink(path);
	if (collect("after", 3000000, inOrder, lastIndex) != 1) {
		printf("FAIL: no notification after the registrar was continued\n");
		failures++;
	} else {
		printf("ok: notifications arrive after the registrar was "
			"continued\n");
	}

	int32 areasAfter = count_messaging_areas();
	printf("the kernel has %d messaging areas now\n", (int)areasAfter);

	_kern_stop_notifying(sPort, 1);
	rmdir(directory);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

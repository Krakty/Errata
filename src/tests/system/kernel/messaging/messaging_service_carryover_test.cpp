/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the notifications the kernel has for userland while there is
	no registrar are delivered once the registrar is back.

	The kernel hands node monitor and system notifications to the registrar,
	which delivers them. What it queued between the end of a registrar and
	the start of the next one used to be thrown away when the new registrar
	registered: everything that watched a node or a team missed what
	happened in between, without knowing.

	The test watches a directory, a file and a team, kills the registrar,
	and while there is none creates, renames and removes entries in the
	directory, changes the file and its attributes, and kills the team. All
	notifications must arrive, in order, after the registrar was restarted.

	With --overflow, far more notifications are caused in the gap than the
	kernel keeps: it must keep the oldest ones, drop the others, and deliver
	new ones as before afterwards.

	Kills the registrar several times: run it in a test system only.
	Usage: messaging_service_carryover_test [--entries <count>] [--overflow]
*/


#include <Message.h>
#include <NodeMonitor.h>
#include <OS.h>

#include <syscalls.h>
#include <system_info.h>

#include <errno.h>
#include <fcntl.h>
#include <fs_attr.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


static const int32 kDirectoryToken = 1;
static const int32 kFileToken = 2;
static const int32 kTeamToken = 3;

static port_id sPort;
static char sDirectory[B_PATH_NAME_LENGTH];


struct Received {
	int32	created;
		// entries reported as created, which must come in order
	bool	createdInOrder;
	int32	moved;
	int32	removed;
	int32	statChanged;
	int32	attrChanged;
	int32	teamDeleted;
	int32	other;
};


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
team_exists(team_id team)
{
	team_info info;
	return get_team_info(team, &info) == B_OK;
}


/*!	Reads notifications until none has come for \a idleTimeout, and counts
	those of the round \a prefix ("<prefix>-<index>" entries).
*/
static void
collect(const char* prefix, team_id team, bigtime_t idleTimeout,
	Received& received)
{
	size_t prefixLength = strlen(prefix);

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
		if (size < 0 || message.Unflatten(buffer) != B_OK) {
			free(buffer);
			received.other++;
			continue;
		}
		free(buffer);

		int32 opcode = message.GetInt32("opcode", -1);
		if (message.what == B_SYSTEM_OBJECT_UPDATE) {
			if (opcode == B_TEAM_DELETED
				&& message.GetInt32("team", -1) == team) {
				received.teamDeleted++;
			} else
				received.other++;
			continue;
		}
		if (message.what != B_NODE_MONITOR) {
			received.other++;
			continue;
		}

		const char* name = message.GetString("name", "");
		switch (opcode) {
			case B_ENTRY_CREATED:
				if (strncmp(name, prefix, prefixLength) == 0
					&& name[prefixLength] == '-') {
					if (atoi(name + prefixLength + 1) != received.created
						&& received.createdInOrder) {
						printf("creation %d was delivered where %d was "
							"expected\n", atoi(name + prefixLength + 1),
							(int)received.created);
						received.createdInOrder = false;
					}
					received.created++;
				} else
					received.other++;
				break;
			case B_ENTRY_MOVED:
				if (strncmp(name, prefix, prefixLength) == 0)
					received.moved++;
				else
					received.other++;
				break;
			case B_ENTRY_REMOVED:
				if (strncmp(name, prefix, prefixLength) == 0
					&& strcmp(name + prefixLength, "-moved") == 0) {
					received.removed++;
				} else
					received.other++;
				break;
			case B_STAT_CHANGED:
				received.statChanged++;
				break;
			case B_ATTR_CHANGED:
				if (strcmp(message.GetString("attr", ""), prefix) == 0)
					received.attrChanged++;
				else
					received.other++;
				break;
			default:
				received.other++;
				break;
		}
	}
}


static void
entry_path(char* path, size_t size, const char* prefix, int32 index,
	bool longName)
{
	// a long name makes for a long notification
	static char padding[201];
	if (padding[0] == '\0')
		memset(padding, 'x', sizeof(padding) - 1);

	snprintf(path, size, "%s/%s-%d%s", sDirectory, prefix, (int)index,
		longName ? padding : "");
}


/*!	Kills the registrar, and returns when it is gone.
	\return When that was, or -1 if there is no registrar.
*/
static bigtime_t
kill_registrar()
{
	team_id registrar = find_team("servers/registrar");
	if (registrar < 0)
		return -1;

	kill(registrar, SIGKILL);
	while (team_exists(registrar))
		snooze(1000);
	return system_time();
}


static team_id
wait_for_registrar(bigtime_t timeout)
{
	bigtime_t start = system_time();
	while (system_time() - start < timeout) {
		team_id team = find_team("servers/registrar");
		if (team >= 0)
			return team;
		snooze(20000);
	}
	return -1;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	int32 entries = 300;
		// their notifications need several of the kernel's areas
	bool overflow = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--entries") == 0 && i + 1 < argc)
			entries = atoi(argv[++i]);
		else if (strcmp(argv[i], "--overflow") == 0)
			overflow = true;
		else {
			fprintf(stderr, "usage: %s [--entries <count>] [--overflow]\n",
				argv[0]);
			return 2;
		}
	}
	if (overflow && entries < 12000)
		entries = 12000;

	int failures = 0;

	sPort = create_port(100, "carryover notifications");
	snprintf(sDirectory, sizeof(sDirectory), "/boot/home/carryover-test-%d",
		(int)getpid());
	char path[B_PATH_NAME_LENGTH + 32];
	char otherPath[B_PATH_NAME_LENGTH + 32];
	snprintf(path, sizeof(path), "rm -rf %s", sDirectory);
	system(path);
	if (mkdir(sDirectory, 0755) != 0) {
		printf("FAIL: cannot create %s: %s\n", sDirectory, strerror(errno));
		return 1;
	}

	struct stat directoryStat;
	stat(sDirectory, &directoryStat);
	status_t status = _kern_start_watching(directoryStat.st_dev,
		directoryStat.st_ino, B_WATCH_DIRECTORY, sPort, kDirectoryToken);
	if (status != B_OK) {
		printf("FAIL: cannot watch the directory: %s\n", strerror(status));
		return 1;
	}

	// The watched file is not in the watched directory, so that each change
	// is reported once.
	char filePath[B_PATH_NAME_LENGTH];
	snprintf(filePath, sizeof(filePath), "%s.file", sDirectory);
	int file = open(filePath, O_RDWR | O_CREAT | O_TRUNC, 0644);
	struct stat fileStat;
	if (file < 0 || fstat(file, &fileStat) != 0) {
		printf("FAIL: cannot create %s: %s\n", filePath, strerror(errno));
		return 1;
	}
	status = _kern_start_watching(fileStat.st_dev, fileStat.st_ino,
		B_WATCH_STAT | B_WATCH_ATTR, sPort, kFileToken);
	if (status != B_OK) {
		printf("FAIL: cannot watch the file: %s\n", strerror(status));
		return 1;
	}

	// with a registrar, notifications arrive
	Received received;
	memset(&received, 0, sizeof(received));
	received.createdInOrder = true;
	entry_path(path, sizeof(path), "live", 0, false);
	close(open(path, O_WRONLY | O_CREAT, 0644));
	collect("live", -1, 3000000, received);
	if (received.created != 1) {
		printf("FAIL: no notification with the registrar running\n");
		return 1;
	}
	printf("ok: notifications arrive with the registrar running\n");

	// Open a gap without a registrar that is long enough: a registrar that
	// is killed again soon after its launch is restarted with a growing
	// delay. Everything must have happened before there is a registrar
	// again, or the attempt doesn't count.
	bool inGap = false;
	char prefix[32];
	team_id child = -1;
	bigtime_t gap = 0;
	bigtime_t killed = 0;
	for (int attempt = 1; attempt <= 8 && !inGap; attempt++) {
		snprintf(prefix, sizeof(prefix), "gap%d", attempt);

		child = fork();
		if (child == 0) {
			execl("/bin/sleep", "sleep", "600", (char*)NULL);
			_exit(1);
		}
		snooze(50000);
		__start_watching_system(child, B_WATCH_SYSTEM_TEAM_DELETION, sPort,
			kTeamToken);

		if (wait_for_registrar(120000000) < 0) {
			printf("FAIL: no registrar\n");
			return 1;
		}
		// let it start up, and deliver what is under way
		snooze(1000000);
		memset(&received, 0, sizeof(received));
		received.createdInOrder = true;
		collect(prefix, child, 500000, received);

		killed = kill_registrar();
		if (killed < 0) {
			printf("FAIL: no registrar\n");
			return 1;
		}

		int32 created = 0;
		for (; created < entries; created++) {
			entry_path(path, sizeof(path), prefix, created, overflow);
			int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
			if (fd < 0) {
				printf("FAIL: cannot create %s: %s\n", path, strerror(errno));
				return 1;
			}
			close(fd);
			if (overflow && (created % 1000) == 999
				&& find_team("servers/registrar") >= 0) {
				created++;
				break;
			}
		}
		entry_path(path, sizeof(path), prefix, 0, overflow);
		snprintf(otherPath, sizeof(otherPath), "%s/%s-moved", sDirectory,
			prefix);
		rename(path, otherPath);
		unlink(otherPath);
		fchmod(file, 0600 + attempt);
		fs_write_attr(file, prefix, B_STRING_TYPE, 0, "value", 6);
		kill(child, SIGKILL);
		waitpid(child, NULL, 0);
		while (team_exists(child))
			snooze(1000);

		gap = system_time() - killed;
		inGap = find_team("servers/registrar") < 0;
		if (!inGap) {
			printf("attempt %d: the registrar was back within %.3f s, "
				"again\n", attempt, gap / 1000000.0);
			for (int32 i = 1; i < created; i++) {
				entry_path(path, sizeof(path), prefix, i, overflow);
				unlink(path);
			}
		}
	}
	if (!inGap) {
		printf("FAIL: could not do the changes while there was no "
			"registrar\n");
		return 1;
	}
	printf("ok: %d entries created, one renamed and removed, the mode and "
		"an attribute of the file changed and team %d killed in %.3f s "
		"without a registrar\n", (int)entries, (int)child, gap / 1000000.0);

	team_id registrar = wait_for_registrar(120000000);
	if (registrar < 0) {
		printf("FAIL: the registrar was not restarted\n");
		return 1;
	}
	printf("registrar restarted as team %d, %.3f s after the other was "
		"killed\n", (int)registrar, (system_time() - killed) / 1000000.0);

	memset(&received, 0, sizeof(received));
	received.createdInOrder = true;
	collect(prefix, child, 10000000, received);

	printf("received: %d created%s, %d moved, %d removed, %d stat changed, "
		"%d attribute changed, %d team deleted, %d other\n",
		(int)received.created, received.createdInOrder ? "" : " (not in "
		"order)", (int)received.moved, (int)received.removed,
		(int)received.statChanged, (int)received.attrChanged,
		(int)received.teamDeleted, (int)received.other);

	if (overflow) {
		// The oldest notifications are kept, up to the kernel's limit.
		if (received.created <= 0 || received.created >= entries) {
			printf("FAIL: %d of %d creations were delivered, expected the "
				"first of them only\n", (int)received.created, (int)entries);
			failures++;
		} else {
			printf("ok: the first %d of %d creations were delivered\n",
				(int)received.created, (int)entries);
		}
		if (!received.createdInOrder) {
			printf("FAIL: the creations were not delivered in order\n");
			failures++;
		}
	} else {
		if (received.created != entries || !received.createdInOrder) {
			printf("FAIL: %d of %d creations were delivered%s\n",
				(int)received.created, (int)entries,
				received.createdInOrder ? "" : ", not in order");
			failures++;
		} else
			printf("ok: all %d creations were delivered in order\n",
				(int)entries);
		if (received.moved != 1 || received.removed != 1) {
			printf("FAIL: %d renames and %d removals were delivered, "
				"expected one each\n", (int)received.moved,
				(int)received.removed);
			failures++;
		} else
			printf("ok: the rename and the removal were delivered\n");
		if (received.statChanged < 1 || received.attrChanged != 1) {
			printf("FAIL: %d stat and %d attribute changes of the file "
				"were delivered\n", (int)received.statChanged,
				(int)received.attrChanged);
			failures++;
		} else
			printf("ok: the changes of the file were delivered\n");
		if (received.teamDeleted != 1) {
			printf("FAIL: the end of team %d was reported %d times\n",
				(int)child, (int)received.teamDeleted);
			failures++;
		} else
			printf("ok: the end of team %d was delivered\n", (int)child);
	}

	// new notifications arrive as before
	memset(&received, 0, sizeof(received));
	received.createdInOrder = true;
	entry_path(path, sizeof(path), "after", 0, false);
	close(open(path, O_WRONLY | O_CREAT, 0644));
	collect("after", -1, 3000000, received);
	if (received.created != 1) {
		printf("FAIL: no notification after the registrar was restarted\n");
		failures++;
	} else
		printf("ok: notifications arrive after the registrar was "
			"restarted\n");

	_kern_stop_notifying(sPort, kDirectoryToken);
	_kern_stop_notifying(sPort, kFileToken);
	close(file);
	unlink(filePath);
	snprintf(path, sizeof(path), "rm -rf %s", sDirectory);
	system(path);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

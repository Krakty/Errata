/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that the areas through which the kernel hands its notifications
	to the registrar are mapped by the registrar only.

	The areas are in the kernel's address space. The registrar gets its
	mapping from the kernel (_kern_clone_messaging_area()), which checks
	who asks; the areas are not cloneable.

	The test looks for the areas named "messaging" that belong to the
	kernel, and for the registrar's mappings of them, and asks for each one
	with clone_area(), writable and read-only, and with the registrar's
	syscall. Every request must be refused with an error. It does that as
	the user it was started as and, if that is root, also in a child that
	has given up root. A clone it should get nevertheless is deleted at
	once: nothing is done with it.

	The registrar must still be served: the test watches a directory,
	creates a file in it, and waits for the notification, which the kernel
	hands to the registrar through these areas. As root it then does the
	same with a registrar that has several areas to catch up with while
	more notifications are sent: it stops the registrar (SIGSTOP), creates
	and removes 600 files, continues the registrar while a child goes on
	creating files, and waits for the notification of a last file. The
	registrar maps each further area while the kernel adds to them. Run
	that in a test system only; a child continues the registrar after 30
	seconds whatever happens.

	Usage: messaging_area_clone_test
*/


#include <NodeMonitor.h>
#include <OS.h>
#include <image.h>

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


static const uid_t kUnprivilegedUser = 1000;

typedef area_id (*clone_messaging_area_func)(area_id, void**);


/*!	The syscall is looked up, so that the test also builds and runs on a
	system that does not have it.
*/
static clone_messaging_area_func
find_clone_syscall()
{
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		void* function;
		if (get_image_symbol(info.id, "_kern_clone_messaging_area",
				B_SYMBOL_TYPE_TEXT, &function) == B_OK) {
			return (clone_messaging_area_func)function;
		}
	}

	return NULL;
}


/*!	Collects the areas named "messaging" that are in the kernel's address
	space, and the registrar's mappings of them.
*/
static int32
find_messaging_areas(area_id* areas, int32 maxCount)
{
	int32 count = 0;

	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (strcmp(team.args, "kernel_team") != 0
			&& strstr(team.args, "servers/registrar") == NULL) {
			continue;
		}

		area_info info;
		ssize_t cookie = 0;
		while (count < maxCount
			&& get_next_area_info(team.team, &cookie, &info) == B_OK) {
			if (strcmp(info.name, "messaging") == 0)
				areas[count++] = info.area;
		}
	}

	return count;
}


/*!	Asks for every area in every way.
	\return The number of requests that were not refused.
*/
static int
request_areas(const area_id* areas, int32 count,
	clone_messaging_area_func cloneSyscall)
{
	static const uint32 kProtections[] = {
		B_READ_AREA | B_WRITE_AREA, B_READ_AREA
	};

	int granted = 0;

	for (int32 i = 0; i < count; i++) {
		for (int32 k = 0; k < 2; k++) {
			void* address = NULL;
			area_id clone = clone_area("not the registrar", &address,
				B_ANY_ADDRESS, kProtections[k], areas[i]);
			if (clone < 0) {
				printf("ok: uid %d: clone_area() of area %" B_PRId32
					" %s is refused: %s\n", (int)geteuid(), areas[i],
					k == 0 ? "read/write" : "read-only", strerror(clone));
				continue;
			}

			delete_area(clone);
			printf("FAIL: uid %d: clone_area() of area %" B_PRId32 " %s "
				"was not refused\n", (int)geteuid(), areas[i],
				k == 0 ? "read/write" : "read-only");
			granted++;
		}

		if (cloneSyscall != NULL) {
			void* address = NULL;
			area_id clone = cloneSyscall(areas[i], &address);
			if (clone < 0) {
				printf("ok: uid %d: the registrar's syscall is refused for "
					"area %" B_PRId32 ": %s\n", (int)geteuid(), areas[i],
					strerror(clone));
				continue;
			}

			delete_area(clone);
			printf("FAIL: uid %d: the registrar's syscall was not refused "
				"for area %" B_PRId32 "\n", (int)geteuid(), areas[i]);
			granted++;
		}
	}

	return granted;
}


/*!	Watches a directory, creates a file in it, and waits for the
	notification.
	\return Whether it arrived.
*/
static bool
notification_arrives()
{
	char directory[B_PATH_NAME_LENGTH];
	snprintf(directory, sizeof(directory), "/tmp/messaging_area_clone_test-%d",
		(int)getpid());
	mkdir(directory, 0700);

	struct stat st;
	if (stat(directory, &st) != 0) {
		printf("FAIL: cannot create %s: %s\n", directory, strerror(errno));
		return false;
	}

	port_id port = create_port(10, "area clone test");
	status_t status = _kern_start_watching(st.st_dev, st.st_ino,
		B_WATCH_DIRECTORY, port, 1);
	if (status != B_OK) {
		printf("FAIL: cannot watch %s: %s\n", directory, strerror(status));
		delete_port(port);
		rmdir(directory);
		return false;
	}

	char path[B_PATH_NAME_LENGTH + 16];
	snprintf(path, sizeof(path), "%s/file", directory);
	close(open(path, O_WRONLY | O_CREAT, 0600));

	ssize_t size;
	do {
		size = port_buffer_size_etc(port, B_RELATIVE_TIMEOUT, 10000000LL);
	} while (size == B_INTERRUPTED);

	_kern_stop_notifying(port, 1);
	delete_port(port);
	unlink(path);
	rmdir(directory);

	if (size < 0) {
		printf("FAIL: no notification for a new file in a watched "
			"directory: %s\n", strerror(size));
		return false;
	}

	printf("ok: the notification for a new file in a watched directory "
		"arrived\n");
	return true;
}


static bool
contains(const char* buffer, size_t size, const char* what)
{
	const size_t length = strlen(what);
	for (size_t i = 0; i + length <= size; i++) {
		if (buffer[i] == what[0] && memcmp(buffer + i, what, length) == 0)
			return true;
	}
	return false;
}


static int32
count_kernel_areas()
{
	int32 count = 0;
	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (strcmp(team.args, "kernel_team") != 0)
			continue;

		area_info info;
		ssize_t cookie = 0;
		while (get_next_area_info(team.team, &cookie, &info) == B_OK) {
			if (strcmp(info.name, "messaging") == 0)
				count++;
		}
		break;
	}
	return count;
}


/*!	Has the kernel queue notifications in several areas for a registrar
	that is stopped, continues it while more are sent, and waits for the
	notification of a file that is created last.
	\return Whether it arrived.
*/
static bool
queued_notifications_arrive()
{
	team_id registrar = -1;
	team_info team;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &team) == B_OK) {
		if (strstr(team.args, "servers/registrar") != NULL) {
			registrar = team.team;
			break;
		}
	}
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return false;
	}

	char directory[B_PATH_NAME_LENGTH];
	snprintf(directory, sizeof(directory),
		"/tmp/messaging_area_clone_test-%d-queue", (int)getpid());
	mkdir(directory, 0700);

	struct stat st;
	if (stat(directory, &st) != 0) {
		printf("FAIL: cannot create %s: %s\n", directory, strerror(errno));
		return false;
	}

	port_id port = create_port(1000, "area clone test");
	status_t status = _kern_start_watching(st.st_dev, st.st_ino,
		B_WATCH_DIRECTORY, port, 2);
	if (status != B_OK) {
		printf("FAIL: cannot watch %s: %s\n", directory, strerror(status));
		delete_port(port);
		rmdir(directory);
		return false;
	}

	// whatever happens to us, the registrar continues
	pid_t guard = fork();
	if (guard == 0) {
		snooze(30000000);
		kill(registrar, SIGCONT);
		_exit(0);
	}

	char path[B_PATH_NAME_LENGTH + 32];
	snprintf(path, sizeof(path), "%s/queued-entry", directory);

	kill(registrar, SIGSTOP);
	for (int32 i = 0; i < 600; i++) {
		close(open(path, O_WRONLY | O_CREAT, 0600));
		unlink(path);
	}
	const int32 areas = count_kernel_areas();

	// more are sent while the registrar catches up
	pid_t sender = fork();
	if (sender == 0) {
		snprintf(path, sizeof(path), "%s/more-entry", directory);
		const bigtime_t end = system_time() + 3000000;
		while (system_time() < end) {
			close(open(path, O_WRONLY | O_CREAT, 0600));
			unlink(path);
		}
		_exit(0);
	}

	kill(registrar, SIGCONT);
	waitpid(sender, NULL, 0);

	snprintf(path, sizeof(path), "%s/last-entry", directory);
	close(open(path, O_WRONLY | O_CREAT, 0600));

	bool found = false;
	int32 messages = 0;
	const bigtime_t end = system_time() + 30000000;
	while (!found && system_time() < end) {
		char buffer[2048];
		int32 code;
		ssize_t size = read_port_etc(port, &code, buffer, sizeof(buffer),
			B_ABSOLUTE_TIMEOUT, end);
		if (size == B_INTERRUPTED)
			continue;
		if (size < 0)
			break;

		messages++;
		found = contains(buffer, size, "last-entry");
	}

	kill(guard, SIGKILL);
	waitpid(guard, NULL, 0);
	kill(registrar, SIGCONT);

	_kern_stop_notifying(port, 2);
	delete_port(port);
	unlink(path);
	rmdir(directory);

	if (!found) {
		printf("FAIL: the notification for the last file did not arrive "
			"(%" B_PRId32 " notifications did; the kernel had %" B_PRId32
			" areas when the registrar was stopped)\n", messages, areas);
		return false;
	}

	printf("ok: the notification for the last file arrived, after %" B_PRId32
		" others (the kernel had %" B_PRId32 " areas when the registrar was "
		"stopped)\n", messages - 1, areas);
	if (areas < 3) {
		printf("FAIL: the notifications did not take several areas\n");
		return false;
	}

	return true;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);

	clone_messaging_area_func cloneSyscall = find_clone_syscall();
	if (cloneSyscall == NULL)
		printf("note: this system has no _kern_clone_messaging_area()\n");

	area_id areas[64];
	int32 count = find_messaging_areas(areas, 64);
	if (count == 0) {
		printf("FAIL: found no messaging area of the kernel: nothing was "
			"tested\n");
		return 1;
	}

	int failures = request_areas(areas, count, cloneSyscall);

	if (geteuid() == 0) {
		pid_t child = fork();
		if (child < 0) {
			printf("FAIL: fork: %s\n", strerror(errno));
			return 1;
		}

		if (child == 0) {
			if (setgid(kUnprivilegedUser) != 0
				|| setuid(kUnprivilegedUser) != 0 || geteuid() == 0) {
				printf("FAIL: cannot give up root: %s\n", strerror(errno));
				_exit(100);
			}

			int granted = request_areas(areas, count, cloneSyscall);
			_exit(granted > 99 ? 99 : granted);
		}

		int childStatus = 0;
		waitpid(child, &childStatus, 0);
		if (!WIFEXITED(childStatus)) {
			printf("FAIL: the child was ended by signal %d\n",
				WTERMSIG(childStatus));
			failures++;
		} else
			failures += WEXITSTATUS(childStatus);
	}

	if (failures > 0) {
		printf("FAILED: %d requests for the kernel's messaging areas were "
			"not refused\n", failures);
		return 1;
	}

	if (!notification_arrives()
		|| (geteuid() == 0 && !queued_notifications_arrive())) {
		printf("FAILED: the registrar is not served\n");
		return 1;
	}

	printf("PASSED: %" B_PRId32 " messaging areas, every request refused\n",
		count);
	return 0;
}

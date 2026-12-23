/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	_kern_read_port_info_etc() reads a message from a port and reports who
	wrote that very message. get_port_message_info_etc() reports the sender
	of the message that is first in the port when it is called: a reader
	that asks first and reads then can be given another message than the
	one it asked about, since any team may read from a port.

	Two messages of the same size are written to a port, the first by this
	team, the second by a child with another effective user. The info of
	the first one is asked for, then a second child (another reader of the
	port) takes the first message away. The read that follows gets the
	second message, and has to report the first child as its sender, not
	this team. Also checked: the size that is reported is that of the whole
	message when the buffer is too small, a timeout on an empty port, and
	bad arguments.
*/


#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <syscalls.h>


static const uid_t kOtherUser = 4711;
static int sFailures = 0;


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: ", ok ? "ok" : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);

	if (!ok)
		sFailures++;
}


static int
wait_for(pid_t child)
{
	int status = 0;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}


int
main()
{
	const team_id self = getpid();
	const uid_t user = geteuid();
	port_id port = create_port(10, "port read sender test");
	if (port < 0) {
		printf("FAIL: no port: %s\n", strerror(port));
		return 1;
	}

	char first[16] = "first message";
	char second[16] = "second message";

	status_t status = write_port(port, 'frst', first, sizeof(first));
	check(status == B_OK, "this team (%" B_PRId32 ", user %d) wrote the "
		"first message: %s", self, (int)user, strerror(status));

	// the second message, by another team with another effective user
	pid_t writer = fork();
	if (writer == 0) {
		if (user == 0 && seteuid(kOtherUser) != 0)
			_exit(2);
		_exit(write_port(port, 'scnd', second, sizeof(second)) == B_OK
			? 0 : 1);
	}
	int result = wait_for(writer);
	check(result == 0, "team %d wrote the second message (%d)", (int)writer,
		result);
	const uid_t writerUser = user == 0 ? kOtherUser : user;

	port_message_info before;
	status = get_port_message_info_etc(port, &before, B_RELATIVE_TIMEOUT, 0);
	check(status == B_OK && before.sender_team == self
			&& before.size == sizeof(first),
		"the info beforehand is that of the first message: %s, team %"
		B_PRId32 ", %" B_PRIuSIZE " bytes", strerror(status),
		before.sender_team, before.size);

	// another reader of the port takes the first message
	pid_t reader = fork();
	if (reader == 0) {
		char buffer[sizeof(first)];
		int32 code;
		ssize_t bytes = read_port_etc(port, &code, buffer, sizeof(buffer),
			B_RELATIVE_TIMEOUT, 0);
		_exit(bytes == (ssize_t)sizeof(first) && code == 'frst' ? 0 : 1);
	}
	result = wait_for(reader);
	check(result == 0, "team %d read the first message from the port (%d)",
		(int)reader, result);

	// the info of the message that is read
	char buffer[sizeof(second)];
	int32 code = 0;
	port_message_info info;
	memset(&info, 0xff, sizeof(info));
	ssize_t bytes = _kern_read_port_info_etc(port, &code, buffer,
		sizeof(buffer), B_RELATIVE_TIMEOUT, 0, &info, sizeof(info));
	check(bytes == (ssize_t)sizeof(second) && code == 'scnd'
			&& memcmp(buffer, second, sizeof(second)) == 0,
		"the read got the second message: %" B_PRIdSSIZE " bytes, code %.4s",
		bytes, (char*)&code);
	check(info.sender_team == writer && info.sender == writerUser
			&& info.size == sizeof(second),
		"its sender is the team that wrote it: team %" B_PRId32 " (%d wrote "
		"it, the info beforehand said %" B_PRId32 "), user %d (%d), %"
		B_PRIuSIZE " bytes", info.sender_team, (int)writer,
		before.sender_team, (int)info.sender, (int)writerUser, info.size);

	// a buffer that is too small: the size is that of the message
	char large[64];
	memset(large, 'x', sizeof(large));
	write_port(port, 'larg', large, sizeof(large));
	char small[8];
	bytes = _kern_read_port_info_etc(port, &code, small, sizeof(small),
		B_RELATIVE_TIMEOUT, 0, &info, sizeof(info));
	check(bytes == (ssize_t)sizeof(small) && info.size == sizeof(large)
			&& info.sender_team == self && info.sender == user,
		"a message that is cut off: %" B_PRIdSSIZE " bytes read of %"
		B_PRIuSIZE ", by team %" B_PRId32, bytes, info.size,
		info.sender_team);

	// nothing to read
	bytes = _kern_read_port_info_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 0, &info, sizeof(info));
	check(bytes == B_WOULD_BLOCK, "an empty port: %s", strerror(bytes));
	bytes = _kern_read_port_info_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 100000, &info, sizeof(info));
	check(bytes == B_TIMED_OUT, "an empty port, with a timeout: %s",
		strerror(bytes));

	// bad arguments leave the message in the port
	write_port(port, 'keep', first, sizeof(first));
	bytes = _kern_read_port_info_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 0, NULL, sizeof(info));
	check(bytes == B_BAD_VALUE, "no info: %s", strerror(bytes));
	bytes = _kern_read_port_info_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 0, &info, sizeof(info) - 1);
	check(bytes == B_BAD_VALUE, "an info of another size: %s",
		strerror(bytes));
	bytes = _kern_read_port_info_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 0, (port_message_info*)(addr_t)0x10,
		sizeof(info));
	check(bytes == B_BAD_ADDRESS, "an info at a bad address: %s",
		strerror(bytes));
	check(port_count(port) == 1, "the message is still in the port (%"
		B_PRId32 ")", (int32)port_count(port));

	delete_port(port);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}

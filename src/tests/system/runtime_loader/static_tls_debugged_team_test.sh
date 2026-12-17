#!/bin/bash
# SPDX-License-Identifier: MIT
#
# A program started under a debugger must start: the runtime loader sets up
# the static TLS with _kern_set_static_tls(), which refused with
# B_NOT_ALLOWED whenever the team had more than one thread. A team debugger
# adds its nub thread (a kernel thread) to the team before the program runs,
# so every program run under gdb died with "Could not set up the static TLS:
# Operation not allowed".
#
# The test loads a child suspended, installs itself as the child's team
# debugger, lets it run (continuing any thread the debugger stops) and checks
# that the child exits normally. Run on Haiku with a C compiler. Exits
# non-zero on failure.
set -u
work=$(mktemp -d "$PWD/tls-debugged.XXXXXX")
trap 'rm -rf "$work"' EXIT
cd "$work" || exit 2

cat > child.c <<'EOF'
#include <stdio.h>
__thread int value = 41;
int main(void) { printf("child ran, TLS %d\n", ++value); return value - 42; }
EOF

cat > test.c <<'EOF'
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>
#include <debugger.h>
#include <image.h>

extern char** environ;

int
main(int argc, const char** argv)
{
	const char* args[] = { argv[1], NULL };
	thread_id child = load_image(1, args, (const char**)environ);
	if (child < 0) {
		printf("FAIL: load_image: %s\n", strerror(child));
		return 1;
	}
	port_id port = create_port(10, "tls debugger");
	port_id nubPort = install_team_debugger(child, port);
	if (nubPort < 0) {
		printf("FAIL: install_team_debugger: %s\n", strerror(nubPort));
		kill_thread(child);
		return 1;
	}
	resume_thread(child);

	for (;;) {
		debug_debugger_message_data message;
		int32 code;
		ssize_t size = read_port_etc(port, &code, &message, sizeof(message),
			B_RELATIVE_TIMEOUT, 30000000);
		if (size < 0) {
			printf("FAIL: no debugger message: %s\n", strerror(size));
			kill_thread(child);
			return 1;
		}
		if (code == B_DEBUGGER_MESSAGE_TEAM_DELETED)
			break;
		// The thread may wait for us: let it go on.
		debug_nub_continue_thread continueMessage;
		continueMessage.thread = message.origin.thread;
		continueMessage.handle_event = B_THREAD_DEBUG_HANDLE_EVENT;
		continueMessage.single_step = false;
		write_port(nubPort, B_DEBUG_MESSAGE_CONTINUE_THREAD,
			&continueMessage, sizeof(continueMessage));
	}

	status_t exitValue = -1;
	wait_for_thread(child, &exitValue);
	int ok = exitValue == 0;
	printf("%s: debugged child exit value %" B_PRId32 "\n",
		ok ? "PASS" : "FAIL", exitValue);
	return !ok;
}
EOF

gcc -O2 child.c -o child || exit 2
gcc -O2 -fPIE -pie child.c -o child-pie || exit 2
gcc -O2 test.c -o test || exit 2
failures=0
./test "$work/child" || failures=$((failures + 1))
./test "$work/child-pie" || failures=$((failures + 1))
./test /bin/true || failures=$((failures + 1))
echo "$failures failures"
exit $((failures != 0))

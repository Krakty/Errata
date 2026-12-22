/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku tickets #20478 and #19680: MediaPlayer crashed
	in BHandler::Looper() on quit. Audio peak notifications wait in the global
	EventQueue with a raw pointer to the peak view, and could fire after the
	window had deleted it.

	Runs MediaPlayer under the guarded heap on the given file several times,
	quits it while it plays and checks that it exits normally.

	Usage: MediaPlayerQuitWhilePlayingTest <media file with audio> [rounds]
*/


#include <Application.h>
#include <Messenger.h>
#include <OS.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char* kSignature = "application/x-vnd.Haiku-MediaPlayer";


int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <media file> [rounds]\n", argv[0]);
		return 2;
	}
	int rounds = argc > 2 ? atoi(argv[2]) : 5;

	BApplication app("application/x-vnd.RenkuOS-mediaplayer-quit-test");

	int failures = 0;
	for (int i = 0; i < rounds; i++) {
		pid_t pid = fork();
		if (pid == 0) {
			setenv("LD_PRELOAD", "libroot_debug.so", 1);
			setenv("MALLOC_DEBUG", "g", 1);
			execl("/boot/system/apps/MediaPlayer", "MediaPlayer", argv[1],
				(char*)NULL);
			_exit(127);
		}

		// Let it play for a while (two to four seconds).
		snooze(2000000 + (i % 3) * 1000000);

		BMessenger player(kSignature, pid);
		player.SendMessage(B_QUIT_REQUESTED);

		int status = 0;
		bool exited = false;
		for (int wait = 0; wait < 300; wait++) {
			if (waitpid(pid, &status, WNOHANG) == pid) {
				exited = true;
				break;
			}
			snooze(100000);
		}
		if (!exited) {
			printf("FAIL: round %d: MediaPlayer did not quit\n", i);
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			failures++;
		} else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			printf("FAIL: round %d: MediaPlayer ended with status 0x%x\n", i,
				status);
			failures++;
		} else
			printf("ok: round %d\n", i);
	}

	printf("%d rounds, %d failures: %s\n", rounds, failures,
		failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

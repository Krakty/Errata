/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	A write to the master of a pty that echoes waits in two writer queues:
	the slave's, for room in the slave's input buffer, and the master's own,
	for room for the echo. A program on the slave that writes output and does
	not read its input fills the input buffer; the master write then blocks.
	It used to keep its place at the head of the master's writer queue while
	it did, so the program's output blocked behind it for good (Haiku ticket
	#11626: Terminal froze when more than a buffer of text was pasted into a
	running ping).

	The test blocks a master write that way and checks that
	 - output written to the slave still gets to the master,
	 - the master write finishes once the slave's input is read,
	 - nothing of the input or of its echo is lost or duplicated.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include <OS.h>


static const size_t kLineLength = 64;
static const size_t kLineCount = 128;
	// 8192 bytes: twice the size of the tty's input buffer
static const char* const kMarker = "@slave-output@";
static const bigtime_t kTimeout = 20 * 1000000LL;

static int sMaster = -1;
static int sSlave = -1;
static int sFailed;

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static size_t sMasterWritten;
static bool sMasterWriteDone;
static bool sSlaveWriteDone;
static size_t sEchoBytes;
static size_t sMarkerMatched;
static bool sMarkerSeen;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	fflush(stdout);
	if (!ok)
		sFailed++;
}


static void
watchdog(int)
{
	static const char kMessage[] = "FAIL watchdog: test did not finish\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void*
master_writer(void*)
{
	char line[kLineLength];
	memset(line, 'x', sizeof(line));
	line[kLineLength - 1] = '\n';

	for (size_t i = 0; i < kLineCount; i++) {
		size_t done = 0;
		while (done < sizeof(line)) {
			ssize_t written = write(sMaster, line + done, sizeof(line) - done);
			if (written <= 0)
				return NULL;
			done += written;
			pthread_mutex_lock(&sLock);
			sMasterWritten += written;
			pthread_mutex_unlock(&sLock);
		}
	}

	pthread_mutex_lock(&sLock);
	sMasterWriteDone = true;
	pthread_mutex_unlock(&sLock);
	return NULL;
}


/*!	Stands in for the terminal emulator's reader thread: takes everything off
	the master, the echo as well as the slave's output.
*/
static void*
master_reader(void*)
{
	const size_t markerLength = strlen(kMarker);
	char buffer[512];
	while (true) {
		ssize_t got = read(sMaster, buffer, sizeof(buffer));
		if (got <= 0)
			return NULL;

		pthread_mutex_lock(&sLock);
		for (ssize_t i = 0; i < got; i++) {
			if (buffer[i] == 'x') {
				sEchoBytes++;
			} else if (!sMarkerSeen && buffer[i] == kMarker[sMarkerMatched]) {
				if (++sMarkerMatched == markerLength)
					sMarkerSeen = true;
			}
		}
		pthread_mutex_unlock(&sLock);
	}
}


static void*
slave_writer(void*)
{
	char output[64];
	int length = snprintf(output, sizeof(output), "%s\n", kMarker);
	if (write(sSlave, output, length) == length) {
		pthread_mutex_lock(&sLock);
		sSlaveWriteDone = true;
		pthread_mutex_unlock(&sLock);
	}
	return NULL;
}


template<typename Condition>
static bool
wait_for(Condition condition)
{
	bigtime_t end = system_time() + kTimeout;
	while (true) {
		pthread_mutex_lock(&sLock);
		bool result = condition();
		pthread_mutex_unlock(&sLock);
		if (result || system_time() > end)
			return result;
		snooze(10000);
	}
}


static bool master_write_done() { return sMasterWriteDone; }
static bool slave_write_done() { return sSlaveWriteDone; }
static bool marker_seen() { return sMarkerSeen; }
static bool echo_complete()
	{ return sEchoBytes >= kLineCount * (kLineLength - 1); }


int
main()
{
	signal(SIGALRM, watchdog);
	alarm(120);

	sMaster = posix_openpt(O_RDWR | O_NOCTTY);
	if (sMaster < 0 || grantpt(sMaster) != 0 || unlockpt(sMaster) != 0) {
		printf("FAIL open master: %s\n", strerror(errno));
		return 1;
	}
	sSlave = open(ptsname(sMaster), O_RDWR | O_NOCTTY);
	if (sSlave < 0) {
		printf("FAIL open slave: %s\n", strerror(errno));
		return 1;
	}

	struct termios settings;
	check(tcgetattr(sSlave, &settings) == 0
			&& (settings.c_lflag & (ECHO | ICANON)) == (ECHO | ICANON),
		"pty starts in canonical mode with echo");

	pthread_t reader, writer, slaveWriter;
	pthread_create(&reader, NULL, master_reader, NULL);
	pthread_create(&writer, NULL, master_writer, NULL);

	// The master write must block: nobody reads the slave. Wait until it has
	// stopped making progress.
	size_t written = 0;
	for (int i = 0; i < 400; i++) {
		snooze(50000);
		pthread_mutex_lock(&sLock);
		size_t now = sMasterWritten;
		pthread_mutex_unlock(&sLock);
		if (now == written && now > 0 && i >= 10)
			break;
		written = now;
	}
	pthread_mutex_lock(&sLock);
	bool blocked = !sMasterWriteDone;
	pthread_mutex_unlock(&sLock);
	printf("master write stopped after %zu of %zu bytes\n", written,
		kLineCount * kLineLength);
	check(blocked, "master write blocks while the slave's input is not read");

	// The slave's output must get through all the same.
	pthread_create(&slaveWriter, NULL, slave_writer, NULL);
	check(wait_for(slave_write_done),
		"slave output is written while a master write is blocked");
	check(wait_for(marker_seen),
		"slave output arrives at the master while a master write is blocked");

	// Now read the slave's input: the master write must finish, and every
	// line must arrive intact.
	size_t lines = 0;
	size_t badLines = 0;
	int flags = fcntl(sSlave, F_GETFL);
	fcntl(sSlave, F_SETFL, flags | O_NONBLOCK);
	bigtime_t end = system_time() + kTimeout;
	while (lines < kLineCount && system_time() < end) {
		char line[256];
		ssize_t got = read(sSlave, line, sizeof(line));
		if (got <= 0) {
			snooze(5000);
			continue;
		}
		lines++;
		if ((size_t)got != kLineLength || line[got - 1] != '\n'
			|| memchr(line, '\n', got) != line + got - 1) {
			badLines++;
		}
	}
	printf("read %zu lines from the slave, %zu malformed\n", lines, badLines);
	check(lines == kLineCount && badLines == 0,
		"all input lines arrive at the slave intact");
	check(wait_for(master_write_done),
		"master write finishes once the slave's input is read");
	check(wait_for(echo_complete), "the whole input is echoed");
	snooze(200000);
	pthread_mutex_lock(&sLock);
	printf("echoed %zu of %zu characters\n", sEchoBytes,
		kLineCount * (kLineLength - 1));
	bool echoExact = sEchoBytes == kLineCount * (kLineLength - 1);
	pthread_mutex_unlock(&sLock);
	check(echoExact, "no echo is duplicated");

	printf("%s\n", sFailed == 0 ? "ALL PASS" : "SOME FAILED");
	fflush(stdout);
	_exit(sFailed == 0 ? 0 : 1);
}

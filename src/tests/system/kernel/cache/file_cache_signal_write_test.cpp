/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Signals threads while they write a file faster than the disk can take
	it, and checks that no write fails or comes back short.

	A write that dirties pages faster than they can be written back waits
	until the modified page quota allows more. That wait used to be
	interruptible by any signal: a signal to the writer, or to its team
	(which interrupts every thread of the team, even if just one of them
	will handle it), made the write return EINTR, or a short count if some
	of it had been copied already, whether the handler had SA_RESTART or not,
	and even if the signal was ignored. Programs don't expect that of a
	regular file: GNU ld, for one, takes a short write of its output file for
	a full disk.

	Every mode runs writer threads that rewrite their files in 1 MiB writes
	and, now and then, in one big write, while a signaler thread sends
	signals:
		handler		SIGUSR1 to the writers, handler without SA_RESTART
		restart		SIGUSR1 to the writers, handler with SA_RESTART
		ignored		SIGWINCH (ignored by default) to the writers
		team		SIGUSR2 to the team, handler without SA_RESTART
		child		short-lived children, whose SIGCHLD (ignored by
					default) goes to the team
		join		no signal: waits for the writers with a timeout of zero
					(as pthread_join() does without one), which resumed them
					even if they weren't suspended, and so interrupted
					their write
	A write must return the full count, and the handler must have run
	(in the modes that have one).

	Finally, a child process writes the same way and gets SIGKILL: it must
	die quickly, as the wait still ends for a kill signal.

	Usage: file_cache_signal_write_test [-m MiB per file] [-b MiB big write]
		[-s seconds per mode] [-w writers] [-k kill limit in seconds]
		directory
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>


static const size_t kChunkSize = 1024 * 1024;
static const int kMaxWriters = 16;

enum {
	MODE_HANDLER,
	MODE_RESTART,
	MODE_IGNORED,
	MODE_TEAM,
	MODE_CHILD,
	MODE_JOIN,
	MODE_COUNT
};

static const char* kModeNames[MODE_COUNT] = {
	"handler", "restart", "ignored", "team", "child", "join"
};

static const char* sDirectory;
static int sMiB = 256;
static int sBigMiB = 64;
static int sSeconds = 10;
static int sWriterCount = 4;
static double sKillLimit = 10.0;

static volatile int sStop;
static volatile int64_t sHandled;
static pthread_t sWriters[kMaxWriters];

struct WriterStats {
	int64_t	writes;
	int64_t	bigWrites;
	int64_t	shortWrites;
	int64_t	errors;
	int64_t	interrupted;
	int64_t	maxLatency;
};

static WriterStats sStats[kMaxWriters];


static int64_t
now_us()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}


static void
handle_signal(int)
{
	__sync_fetch_and_add(&sHandled, 1);
}


static void
set_handler(int signal, bool restart)
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handle_signal;
	sigemptyset(&action.sa_mask);
	action.sa_flags = restart ? SA_RESTART : 0;
	sigaction(signal, &action, NULL);
}


/*!	Writes \a size bytes at \a offset in one call, and accounts for the
	result. Returns false if the write failed or came back short.
*/
static bool
checked_write(int fd, const char* buffer, size_t size, off_t offset,
	WriterStats& stats, const char* path)
{
	int64_t start = now_us();
	ssize_t written = pwrite(fd, buffer, size, offset);
	int64_t latency = now_us() - start;
	if (latency > stats.maxLatency)
		stats.maxLatency = latency;

	if (written == (ssize_t)size)
		return true;

	if (written < 0) {
		if (errno == EINTR)
			stats.interrupted++;
		else
			stats.errors++;
		if (stats.errors + stats.interrupted <= 3) {
			fprintf(stderr, "write %s at %lld, %zu bytes: %s\n", path,
				(long long)offset, size, strerror(errno));
		}
	} else {
		stats.shortWrites++;
		if (stats.shortWrites <= 3) {
			fprintf(stderr, "write %s at %lld: %zd of %zu bytes\n", path,
				(long long)offset, written, size);
		}
	}
	return false;
}


/*!	Rewrites the file over and over: 1 MiB writes, and every few rounds the
	first sBigMiB in a single write, like a linker writing its output.
	Never syncs, so that the modified page quota is what holds it back.
*/
static void
write_loop(int index, char* big, WriterStats& stats)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/sigwrite.%d", sDirectory, index);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		stats.errors++;
		return;
	}

	size_t bigSize = (size_t)sBigMiB * kChunkSize;
	off_t fileSize = (off_t)sMiB * kChunkSize;
	int round = 0;
	while (!sStop) {
		off_t offset = 0;
		if (bigSize > 0 && (round % 2) == 1) {
			checked_write(fd, big, bigSize, 0, stats, path);
			stats.bigWrites++;
			offset = bigSize;
		}
		for (; offset < fileSize && !sStop; offset += kChunkSize) {
			checked_write(fd, big, kChunkSize, offset, stats, path);
			stats.writes++;
		}
		round++;
	}

	close(fd);
	unlink(path);
}


static char*
make_buffer()
{
	size_t size = (size_t)(sBigMiB > 0 ? sBigMiB : 1) * kChunkSize;
	char* buffer = (char*)malloc(size);
	if (buffer == NULL) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}
	for (size_t i = 0; i < size; i++)
		buffer[i] = (char)(i * 31 + 7);
	return buffer;
}


static char* sBuffer;


static void*
writer(void* data)
{
	int index = (int)(intptr_t)data;
	write_loop(index, sBuffer, sStats[index]);
	return NULL;
}


/*!	Runs one mode, and returns true if it passed. */
static bool
run_mode(int mode)
{
	memset(sStats, 0, sizeof(sStats));
	sHandled = 0;
	sStop = 0;

	switch (mode) {
		case MODE_HANDLER:
			set_handler(SIGUSR1, false);
			break;
		case MODE_RESTART:
			set_handler(SIGUSR1, true);
			break;
		case MODE_IGNORED:
			signal(SIGWINCH, SIG_DFL);
			break;
		case MODE_TEAM:
			set_handler(SIGUSR2, false);
			break;
		case MODE_CHILD:
			signal(SIGCHLD, SIG_DFL);
			break;
	}

	for (int i = 0; i < sWriterCount; i++)
		pthread_create(&sWriters[i], NULL, writer, (void*)(intptr_t)i);

	int64_t signals = 0;
	int64_t end = now_us() + (int64_t)sSeconds * 1000000;
	while (now_us() < end) {
		switch (mode) {
			case MODE_HANDLER:
			case MODE_RESTART:
				pthread_kill(sWriters[signals % sWriterCount], SIGUSR1);
				break;
			case MODE_IGNORED:
				pthread_kill(sWriters[signals % sWriterCount], SIGWINCH);
				break;
			case MODE_TEAM:
				kill(getpid(), SIGUSR2);
				break;
			case MODE_JOIN:
			{
				thread_id thread = get_pthread_thread_id(
					sWriters[signals % sWriterCount]);
				status_t returnCode;
				wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 0, &returnCode);
				break;
			}
			case MODE_CHILD:
			{
				pid_t child = fork();
				if (child == 0)
					_exit(0);
				if (child > 0)
					waitpid(child, NULL, 0);
				break;
			}
		}
		signals++;
		usleep(mode == MODE_CHILD ? 10000 : 2000);
	}

	sStop = 1;
	for (int i = 0; i < sWriterCount; i++)
		pthread_join(sWriters[i], NULL);

	WriterStats total;
	memset(&total, 0, sizeof(total));
	for (int i = 0; i < sWriterCount; i++) {
		total.writes += sStats[i].writes;
		total.bigWrites += sStats[i].bigWrites;
		total.shortWrites += sStats[i].shortWrites;
		total.errors += sStats[i].errors;
		total.interrupted += sStats[i].interrupted;
		if (sStats[i].maxLatency > total.maxLatency)
			total.maxLatency = sStats[i].maxLatency;
	}

	bool handlerExpected = mode == MODE_HANDLER || mode == MODE_RESTART
		|| mode == MODE_TEAM;
	bool passed = total.shortWrites == 0 && total.errors == 0
		&& total.interrupted == 0 && (!handlerExpected || sHandled > 0)
		&& total.writes > 0;

	printf("%-8s %s: %lld signals, %lld handled, %lld writes, %lld big writes,"
		" %lld short, %lld EINTR, %lld other errors, max write %.3f s\n",
		kModeNames[mode], passed ? "pass" : "FAIL", (long long)signals,
		(long long)sHandled, (long long)total.writes,
		(long long)total.bigWrites, (long long)total.shortWrites,
		(long long)total.interrupted, (long long)total.errors,
		total.maxLatency / 1000000.0);
	fflush(stdout);
	return passed;
}


/*!	A child writes like the writers do, then gets SIGKILL: returns true if it
	was gone within the limit.
*/
static bool
run_kill()
{
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "fork: %s\n", strerror(errno));
		return false;
	}
	if (child == 0) {
		WriterStats stats;
		memset(&stats, 0, sizeof(stats));
		sStop = 0;
		write_loop(kMaxWriters, sBuffer, stats);
		_exit(0);
	}

	usleep(sSeconds * 1000000 / 2);

	int64_t start = now_us();
	kill(child, SIGKILL);
	int status;
	waitpid(child, &status, 0);
	double seconds = (now_us() - start) / 1000000.0;

	char path[1024];
	snprintf(path, sizeof(path), "%s/sigwrite.%d", sDirectory, kMaxWriters);
	unlink(path);

	bool passed = WIFSIGNALED(status) && seconds <= sKillLimit;
	printf("kill     %s: child gone %.3f s after SIGKILL (limit %.1f s)%s\n",
		passed ? "pass" : "FAIL", seconds, sKillLimit,
		WIFSIGNALED(status) ? "" : ", but it wasn't killed");
	return passed;
}


static void
usage()
{
	fprintf(stderr, "usage: file_cache_signal_write_test [-m MiB per file]"
		" [-b MiB big write] [-s seconds per mode] [-w writers]"
		" [-k kill limit in seconds] directory\n");
	exit(2);
}


int
main(int argc, char** argv)
{
	int option;
	while ((option = getopt(argc, argv, "m:b:s:w:k:")) != -1) {
		switch (option) {
			case 'm':
				sMiB = atoi(optarg);
				break;
			case 'b':
				sBigMiB = atoi(optarg);
				break;
			case 's':
				sSeconds = atoi(optarg);
				break;
			case 'w':
				sWriterCount = atoi(optarg);
				break;
			case 'k':
				sKillLimit = atof(optarg);
				break;
			default:
				usage();
		}
	}
	if (optind != argc - 1 || sMiB < 1 || sBigMiB < 0 || sBigMiB > sMiB
		|| sSeconds < 1 || sWriterCount < 1 || sWriterCount > kMaxWriters)
		usage();
	sDirectory = argv[optind];

	sBuffer = make_buffer();

	bool passed = true;
	for (int mode = 0; mode < MODE_COUNT; mode++)
		passed &= run_mode(mode);
	passed &= run_kill();

	printf("SIGWRITE %s: %d writers x %d MiB, %d MiB big writes, %d s per"
		" mode\n", passed ? "PASS" : "FAIL", sWriterCount, sMiB, sBigMiB,
		sSeconds);
	return passed ? 0 : 1;
}

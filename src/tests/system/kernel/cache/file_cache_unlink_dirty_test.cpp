/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Unlinks big files while many of their pages are still modified, and
	checks that the page writer keeps working meanwhile.

	While a file system deletes such a file, its vnode is busy, and the page
	writer cannot get a reference to it, so it cannot write the file's
	modified pages (nor does it need to). It used to try again for every one
	of them, over and over, logging "vnode ... is busy!" each time, without
	writing anything else: other writers waiting for the modified page quota
	stalled, and the syslog filled up with millions of lines.

	Writer threads fill the files (without syncing them), then they are all
	unlinked at once, while a probe thread keeps writing another file. The
	test fails if a single write of the probe takes longer than the limit,
	or if the syslog got more than a few "is busy!" lines.

	-P creates the files with that many MiB first, and syncs them, so that
	filling them truncates them (O_TRUNC); -R reads them at random for that
	many seconds before they are unlinked.

	Usage: file_cache_unlink_dirty_test [-f files] [-m MiB per file]
		[-P MiB to create first] [-R seconds to read] [-r rounds]
		[-l probe limit in seconds] [-L syslog line limit] directory
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


static const char* kSyslog = "/var/log/syslog";
static const size_t kChunkSize = 1024 * 1024;

static const char* sDirectory;
static int sMiB = 512;
static int sPreMiB = 0;
static volatile int sStopReaders;
static volatile int sStopProbe;
static volatile int64_t sProbeMaxLatency;
static volatile int64_t sProbeWrites;
static volatile int sProbeErrors;


static int64_t
now_us()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}


static void
file_path(char* path, size_t size, const char* name, int index)
{
	snprintf(path, size, "%s/%s.%d", sDirectory, name, index);
}


static int write_file(const char* path, int flags, int mib, char fill);


static void*
filler(void* data)
{
	int index = (int)(intptr_t)data;
	char path[1024];
	file_path(path, sizeof(path), "dirty", index);

	int fd = write_file(path, O_CREAT | O_TRUNC | O_WRONLY, sMiB,
		0x40 + index);
	if (fd < 0)
		return (void*)1;
	close(fd);
	return NULL;
}


static int
write_file(const char* path, int flags, int mib, char fill)
{
	int fd = open(path, flags, 0644);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return -1;
	}

	char* buffer = (char*)malloc(kChunkSize);
	memset(buffer, fill, kChunkSize);
	for (int i = 0; i < mib; i++) {
		if (write(fd, buffer, kChunkSize) != (ssize_t)kChunkSize) {
			fprintf(stderr, "write %s: %s\n", path, strerror(errno));
			break;
		}
	}
	free(buffer);
	return fd;
}


static void*
precreate(void* data)
{
	int index = (int)(intptr_t)data;
	char path[1024];
	file_path(path, sizeof(path), "dirty", index);

	int fd = write_file(path, O_CREAT | O_TRUNC | O_WRONLY, sPreMiB, 0x20);
	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
	return NULL;
}


static void*
reader(void* data)
{
	int index = (int)(intptr_t)data;
	char path[1024];
	file_path(path, sizeof(path), "dirty", index);

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;

	char buffer[4096];
	uint64_t x = index * 2654435761u + 1;
	const uint64_t pages = (uint64_t)sMiB * 256;
	while (!sStopReaders) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		pread(fd, buffer, sizeof(buffer), (off_t)(x % pages) * 4096);
	}
	close(fd);
	return NULL;
}


static void*
probe(void*)
{
	char path[1024];
	file_path(path, sizeof(path), "probe", 0);

	char* buffer = (char*)malloc(kChunkSize);
	memset(buffer, 0x5a, kChunkSize);

	int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		sProbeErrors++;
		free(buffer);
		return NULL;
	}

	// keep writing new pages, which need room in the modified page quota
	off_t offset = 0;
	while (!sStopProbe) {
		int64_t start = now_us();
		if (pwrite(fd, buffer, kChunkSize, offset) != (ssize_t)kChunkSize) {
			fprintf(stderr, "probe write: %s\n", strerror(errno));
			sProbeErrors++;
			break;
		}
		int64_t latency = now_us() - start;
		if (latency > sProbeMaxLatency)
			sProbeMaxLatency = latency;
		sProbeWrites++;

		offset += kChunkSize;
		if (offset >= 256 * (off_t)kChunkSize) {
			// rewrite the file from its start: its pages stay modified
			offset = 0;
		}
		usleep(1000);
	}

	close(fd);
	unlink(path);
	free(buffer);
	return NULL;
}


/*!	Counts the "is busy!" lines added to the syslog after \a offset,
	including the ones folded into "Last message repeated" lines.
*/
static uint64_t
count_busy_lines(off_t offset)
{
	FILE* file = fopen(kSyslog, "r");
	if (file == NULL)
		return 0;

	if (fseeko(file, offset, SEEK_SET) != 0) {
		fclose(file);
		return 0;
	}

	uint64_t count = 0;
	bool lastWasBusy = false;
	char line[1024];
	while (fgets(line, sizeof(line), file) != NULL) {
		if (strstr(line, " is busy!") != NULL) {
			count++;
			lastWasBusy = true;
			continue;
		}
		const char* repeated = strstr(line, "Last message repeated ");
		if (repeated != NULL) {
			if (lastWasBusy)
				count += strtoull(repeated + 22, NULL, 10);
			continue;
		}
		lastWasBusy = false;
	}

	fclose(file);
	return count;
}


static off_t
syslog_size()
{
	struct stat st;
	if (stat(kSyslog, &st) != 0)
		return 0;
	return st.st_size;
}


int
main(int argc, char** argv)
{
	int files = 16;
	int rounds = 2;
	int readSeconds = 0;
	double limit = 10.0;
	uint64_t lineLimit = 10;

	int option;
	while ((option = getopt(argc, argv, "f:m:P:R:r:l:L:")) != -1) {
		switch (option) {
			case 'P':
				sPreMiB = atoi(optarg);
				break;
			case 'R':
				readSeconds = atoi(optarg);
				break;
			case 'f':
				files = atoi(optarg);
				break;
			case 'm':
				sMiB = atoi(optarg);
				break;
			case 'r':
				rounds = atoi(optarg);
				break;
			case 'l':
				limit = atof(optarg);
				break;
			case 'L':
				lineLimit = strtoull(optarg, NULL, 10);
				break;
			default:
				fprintf(stderr, "usage: %s [-f files] [-m MiB per file] "
					"[-P MiB to create first] [-R seconds to read] "
					"[-r rounds] [-l probe limit in seconds] "
					"[-L syslog line limit] directory\n", argv[0]);
				return 1;
		}
	}
	if (optind != argc - 1 || files < 1 || sMiB < 1) {
		fprintf(stderr, "usage: %s [-f files] [-m MiB per file] "
			"[-P MiB to create first] [-R seconds to read] [-r rounds] "
			"[-l probe limit in seconds] [-L syslog line limit] directory\n",
			argv[0]);
		return 1;
	}
	sDirectory = argv[optind];

	off_t syslogStart = syslog_size();

	pthread_t probeThread;
	pthread_create(&probeThread, NULL, probe, NULL);

	pthread_t* threads = new pthread_t[files];
	int64_t maxUnlinkTime = 0;
	for (int round = 0; round < rounds; round++) {
		if (sPreMiB > 0) {
			for (int i = 0; i < files; i++) {
				pthread_create(&threads[i], NULL, precreate,
					(void*)(intptr_t)i);
			}
			for (int i = 0; i < files; i++)
				pthread_join(threads[i], NULL);
		}

		int64_t start = now_us();
		for (int i = 0; i < files; i++)
			pthread_create(&threads[i], NULL, filler, (void*)(intptr_t)i);
		for (int i = 0; i < files; i++)
			pthread_join(threads[i], NULL);

		if (readSeconds > 0) {
			sStopReaders = 0;
			for (int i = 0; i < files; i++)
				pthread_create(&threads[i], NULL, reader, (void*)(intptr_t)i);
			sleep(readSeconds);
			sStopReaders = 1;
			for (int i = 0; i < files; i++)
				pthread_join(threads[i], NULL);
		}
		int64_t filled = now_us();

		for (int i = 0; i < files; i++) {
			char path[1024];
			file_path(path, sizeof(path), "dirty", i);
			if (unlink(path) != 0)
				fprintf(stderr, "unlink %s: %s\n", path, strerror(errno));
		}
		int64_t unlinked = now_us();
		if (unlinked - filled > maxUnlinkTime)
			maxUnlinkTime = unlinked - filled;

		printf("round %d: filled %d x %d MiB in %.2f s, unlinked in %.2f s, "
			"probe max latency so far %.3f s\n", round, files, sMiB,
			(filled - start) / 1e6, (unlinked - filled) / 1e6,
			sProbeMaxLatency / 1e6);
		fflush(stdout);
	}

	// let the page writer deal with what is left
	sleep(5);
	sStopProbe = 1;
	pthread_join(probeThread, NULL);
	delete[] threads;

	uint64_t busyLines = count_busy_lines(syslogStart);
	bool failed = sProbeMaxLatency > limit * 1e6 || sProbeErrors > 0
		|| busyLines > lineLimit;

	printf("UNLINKDIRTY %s: %d rounds of %d x %d MiB, unlink max %.2f s, "
		"probe %lld writes, max latency %.3f s (limit %.1f s), %d errors, "
		"%llu \"is busy\" syslog lines (limit %llu)\n",
		failed ? "FAIL" : "PASS", rounds, files, sMiB, maxUnlinkTime / 1e6,
		(long long)sProbeWrites, sProbeMaxLatency / 1e6, limit,
		sProbeErrors, (unsigned long long)busyLines,
		(unsigned long long)lineLimit);
	return failed ? 1 : 0;
}

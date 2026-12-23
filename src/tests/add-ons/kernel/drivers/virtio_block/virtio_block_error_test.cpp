/*
 * Copyright 2026, Errata contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Checks what a block device (or a file) returns for requests the host
 * fails. The host injects the errors (see virtio_block_error_qemu_test.sh);
 * this program only issues requests and compares each result with the one
 * expected:
 *
 *	virtio_block_error_test <path> <read|write|flush|fsync> <ok|eio|any>
 *		<offset> <length> <count> <threads>
 *
 * Every thread does <count> requests of <length> bytes at <offset> (flush:
 * the B_FLUSH_DRIVE_CACHE ioctl; fsync: a write followed by fsync(), the
 * result of fsync() is what counts). The exit status is 0 if every request
 * ended as expected ("any": succeeded or failed with EIO).
 *
 *	virtio_block_error_test <path> file <ok|eio|any> <size>
 *
 * Creates the file <path>, writes <size> bytes of a pattern to it, and calls
 * fsync() and close(). "eio": at least one of write(), fsync() and close()
 * must fail with EIO, so that the writer learns its data did not reach the
 * disk. "ok": none of them may fail. "any": either. Whenever none of them
 * failed, the file must read back as written.
 */


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Drivers.h>


enum { kRead, kWrite, kFlush, kFsync };
enum { kExpectOk, kExpectError, kExpectAny };

static const char* sPath;
static int sOperation;
static int sExpected;
static off_t sOffset;
static size_t sLength;
static long sCount;

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static long sSucceeded;
static long sFailedIO;
static long sFailedOther;
static long sShort;


static void*
worker(void* cookie)
{
	const long index = (long)(intptr_t)cookie;
	long succeeded = 0;
	long failedIO = 0;
	long failedOther = 0;
	long shortCount = 0;

	int fd = open(sPath, sOperation == kRead ? O_RDONLY : O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "thread %ld: open %s: %s\n", index, sPath,
			strerror(errno));
		pthread_mutex_lock(&sLock);
		sFailedOther += sCount;
		pthread_mutex_unlock(&sLock);
		return NULL;
	}

	// (not aligned on purpose when the length is odd: the driver has to
	// cope with any buffer)
	uint8_t* buffer = (uint8_t*)malloc(sLength > 0 ? sLength : 1);
	if (buffer == NULL) {
		fprintf(stderr, "thread %ld: out of memory\n", index);
		close(fd);
		pthread_mutex_lock(&sLock);
		sFailedOther += sCount;
		pthread_mutex_unlock(&sLock);
		return NULL;
	}
	memset(buffer, 0x40 + (int)(index & 0x3f), sLength);

	for (long i = 0; i < sCount; i++) {
		ssize_t result = 0;
		errno = 0;
		switch (sOperation) {
			case kRead:
				result = pread(fd, buffer, sLength, sOffset);
				break;
			case kWrite:
				result = pwrite(fd, buffer, sLength, sOffset);
				break;
			case kFlush:
				result = ioctl(fd, B_FLUSH_DRIVE_CACHE, NULL, 0);
				break;
			case kFsync:
				result = pwrite(fd, buffer, sLength, sOffset);
				if (result >= 0)
					result = fsync(fd);
				break;
		}

		if (result < 0) {
			if (errno == EIO)
				failedIO++;
			else {
				if (failedOther == 0) {
					fprintf(stderr, "thread %ld: request %ld: %s\n", index, i,
						strerror(errno));
				}
				failedOther++;
			}
		} else if ((sOperation == kRead || sOperation == kWrite)
			&& (size_t)result != sLength) {
			if (shortCount == 0) {
				fprintf(stderr, "thread %ld: request %ld: %ld of %lu bytes\n",
					index, i, (long)result, (unsigned long)sLength);
			}
			shortCount++;
		} else
			succeeded++;
	}

	free(buffer);
	close(fd);

	pthread_mutex_lock(&sLock);
	sSucceeded += succeeded;
	sFailedIO += failedIO;
	sFailedOther += failedOther;
	sShort += shortCount;
	pthread_mutex_unlock(&sLock);
	return NULL;
}


static uint8_t
pattern_at(off_t position)
{
	return (uint8_t)(position * 131 + (position >> 12) * 7 + 3);
}


static int
file_test(const char* path, const char* expected, off_t size)
{
	static uint8_t buffer[64 * 1024];
	static uint8_t readBuffer[64 * 1024];

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		printf("FAIL: file %s: open: %s\n", path, strerror(errno));
		return 1;
	}

	int writeError = 0;
	off_t written = 0;
	while (written < size && writeError == 0) {
		size_t length = sizeof(buffer);
		if ((off_t)length > size - written)
			length = size - written;
		for (size_t i = 0; i < length; i++)
			buffer[i] = pattern_at(written + i);

		ssize_t bytes = write(fd, buffer, length);
		if (bytes < 0)
			writeError = errno;
		else if (bytes == 0)
			writeError = ENOSPC;
		else
			written += bytes;
	}

	int syncError = fsync(fd) != 0 ? errno : 0;
	int closeError = close(fd) != 0 ? errno : 0;

	bool anyError = writeError != 0 || syncError != 0 || closeError != 0;
	bool onlyIOErrors = (writeError == 0 || writeError == EIO)
		&& (syncError == 0 || syncError == EIO)
		&& (closeError == 0 || closeError == EIO);

	// what was acknowledged must be there
	bool intact = true;
	if (!anyError) {
		fd = open(path, O_RDONLY);
		off_t position = 0;
		while (fd >= 0 && position < size && intact) {
			ssize_t bytes = read(fd, readBuffer, sizeof(readBuffer));
			if (bytes <= 0) {
				intact = false;
				break;
			}
			for (ssize_t i = 0; i < bytes; i++) {
				if (readBuffer[i] != pattern_at(position + i)) {
					intact = false;
					break;
				}
			}
			position += bytes;
		}
		if (fd < 0)
			intact = false;
		else
			close(fd);
	}

	bool passed = onlyIOErrors && intact;
	if (strcmp(expected, "eio") == 0)
		passed = passed && anyError;
	else if (strcmp(expected, "ok") == 0)
		passed = passed && !anyError;

	printf("%s: file %s size %lld: write: %s (%lld bytes), fsync: %s, "
		"close: %s%s, expected %s\n", passed ? "PASS" : "FAIL", path,
		(long long)size, writeError != 0 ? strerror(writeError) : "ok",
		(long long)written, syncError != 0 ? strerror(syncError) : "ok",
		closeError != 0 ? strerror(closeError) : "ok",
		anyError ? "" : intact ? ", read back intact" : ", READ BACK DIFFERS",
		expected);
	return passed ? 0 : 1;
}


int
main(int argc, char** argv)
{
	if (argc == 5 && strcmp(argv[2], "file") == 0
		&& (strcmp(argv[3], "ok") == 0 || strcmp(argv[3], "eio") == 0
			|| strcmp(argv[3], "any") == 0)) {
		return file_test(argv[1], argv[3], strtoll(argv[4], NULL, 0));
	}

	if (argc != 8) {
		fprintf(stderr, "usage: %s <path> <read|write|flush|fsync> "
			"<ok|eio|any> <offset> <length> <count> <threads>\n"
			"       %s <path> file <ok|eio|any> <size>\n", argv[0], argv[0]);
		return 2;
	}

	sPath = argv[1];
	if (strcmp(argv[2], "read") == 0)
		sOperation = kRead;
	else if (strcmp(argv[2], "write") == 0)
		sOperation = kWrite;
	else if (strcmp(argv[2], "flush") == 0)
		sOperation = kFlush;
	else if (strcmp(argv[2], "fsync") == 0)
		sOperation = kFsync;
	else {
		fprintf(stderr, "unknown operation %s\n", argv[2]);
		return 2;
	}

	if (strcmp(argv[3], "ok") == 0)
		sExpected = kExpectOk;
	else if (strcmp(argv[3], "eio") == 0)
		sExpected = kExpectError;
	else if (strcmp(argv[3], "any") == 0)
		sExpected = kExpectAny;
	else {
		fprintf(stderr, "unknown expectation %s\n", argv[3]);
		return 2;
	}

	sOffset = strtoll(argv[4], NULL, 0);
	sLength = strtoul(argv[5], NULL, 0);
	sCount = strtol(argv[6], NULL, 0);
	long threadCount = strtol(argv[7], NULL, 0);
	if (sCount < 1 || threadCount < 1 || threadCount > 256) {
		fprintf(stderr, "invalid count or thread count\n");
		return 2;
	}

	pthread_t threads[256];
	long started = 0;
	for (; started < threadCount; started++) {
		if (pthread_create(&threads[started], NULL, worker,
				(void*)(intptr_t)started) != 0) {
			fprintf(stderr, "cannot create thread %ld\n", started);
			break;
		}
	}
	for (long i = 0; i < started; i++)
		pthread_join(threads[i], NULL);

	const long total = sCount * threadCount;
	bool passed = started == threadCount && sFailedOther == 0 && sShort == 0
		&& sSucceeded + sFailedIO == total;
	if (sExpected == kExpectOk)
		passed = passed && sFailedIO == 0;
	else if (sExpected == kExpectError)
		passed = passed && sSucceeded == 0;

	printf("%s: %s %s offset %lld length %lu: %ld requests, %ld ok, "
		"%ld EIO, %ld other errors, %ld short, expected %s\n",
		passed ? "PASS" : "FAIL", argv[2], sPath, (long long)sOffset,
		(unsigned long)sLength, total, sSucceeded, sFailedIO, sFailedOther,
		sShort, argv[3]);
	return passed ? 0 : 1;
}

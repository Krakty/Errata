/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * readv() on a pipe and on a FIFO is one read into several buffers: it waits
 * only while there is nothing to read, and returns what is there, even if
 * that ends exactly where one of the buffers ends. It used to be a read per
 * buffer, so the read for the next buffer waited for data although the ones
 * before it had got some, and two readers could each get a part of what one
 * readv() should have returned.
 *
 * A call that waits although it must not is ended by an alarm after
 * WAIT_SECONDS and counted as a failure.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


#define WAIT_SECONDS	5

static const char* sKind;
static int sChecks;
static int sFailures;
static volatile sig_atomic_t sAlarmed;
static char sData[65536];


static void
alarm_handler(int)
{
	sAlarmed = 1;
}


static void
check(bool condition, const char* test, const char* what, long value)
{
	sChecks++;
	if (condition)
		return;
	sFailures++;
	printf("FAIL: %s, %s: %s (%ld, errno %s)\n", sKind, test, what, value,
		strerror(errno));
}


/* A pipe, or a FIFO opened at both ends. */
static void
open_pair(bool fifo, int fds[2])
{
	if (!fifo) {
		if (pipe(fds) != 0) {
			perror("pipe");
			exit(2);
		}
		return;
	}

	char path[64];
	snprintf(path, sizeof(path), "/tmp/pipe_readv_test.%d", (int)getpid());
	unlink(path);
	if (mkfifo(path, 0600) != 0) {
		perror("mkfifo");
		exit(2);
	}
	fds[0] = open(path, O_RDONLY | O_NONBLOCK);
	fds[1] = open(path, O_WRONLY);
	unlink(path);
	if (fds[0] < 0 || fds[1] < 0) {
		perror("open fifo");
		exit(2);
	}
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) & ~O_NONBLOCK);
}


static void
put(int fd, const char* data, size_t length)
{
	if (write(fd, data, length) != (ssize_t)length) {
		perror("write");
		exit(2);
	}
}


/* readv() that must not wait. Returns -2 if it did. */
static ssize_t
readv_now(int fd, const struct iovec* vecs, int count)
{
	sAlarmed = 0;
	alarm(WAIT_SECONDS);
	errno = 0;
	ssize_t result = readv(fd, vecs, count);
	int error = errno;
	alarm(0);
	errno = error;
	return sAlarmed ? -2 : result;
}


static void
drain(int fd)
{
	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	char buffer[256];
	while (read(fd, buffer, sizeof(buffer)) > 0)
		;
	fcntl(fd, F_SETFL, flags);
}


static void
test_available(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);

	char a[4], b[4], c[4], big[100];
	struct iovec vecs[4];

	// the data end where a buffer ends
	put(fds[1], "abcd", 4);
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;
	memset(a, 0, 4);
	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == 4 && memcmp(a, "abcd", 4) == 0, "4 bytes for 4+4",
		"returns 4 at once", result);
	drain(fds[0]);

	// two of three buffers
	put(fds[1], "abcdefgh", 8);
	vecs[2].iov_base = c; vecs[2].iov_len = 4;
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(fds[0], vecs, 3);
	check(result == 8 && memcmp(a, "abcd", 4) == 0
		&& memcmp(b, "efgh", 4) == 0, "8 bytes for 4+4+4",
		"returns 8 at once", result);
	drain(fds[0]);

	// the data end inside a buffer
	put(fds[1], "abcdef", 6);
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(fds[0], vecs, 2);
	check(result == 6 && memcmp(a, "abcd", 4) == 0 && memcmp(b, "ef", 2) == 0,
		"6 bytes for 4+4", "returns 6", result);
	drain(fds[0]);

	// a header and a part of what follows it
	put(fds[1], "HEADpayload", 11);
	vecs[1].iov_base = big; vecs[1].iov_len = sizeof(big);
	memset(a, 0, 4); memset(big, 0, sizeof(big));
	result = readv_now(fds[0], vecs, 2);
	check(result == 11 && memcmp(a, "HEAD", 4) == 0
		&& memcmp(big, "payload", 7) == 0, "11 bytes for 4+100",
		"returns 11", result);
	drain(fds[0]);

	// only the header is there
	put(fds[1], "HEAD", 4);
	result = readv_now(fds[0], vecs, 2);
	check(result == 4, "4 bytes for 4+100", "returns 4 at once", result);
	drain(fds[0]);

	// more than the buffers take
	put(fds[1], "abcdefghijkl", 12);
	vecs[1].iov_base = b; vecs[1].iov_len = 4;
	result = readv_now(fds[0], vecs, 2);
	check(result == 8, "12 bytes for 4+4", "returns 8", result);
	result = read(fds[0], big, sizeof(big));
	check(result == 4 && memcmp(big, "ijkl", 4) == 0, "12 bytes for 4+4",
		"the rest is still there", result);

	// empty buffers between the others
	put(fds[1], "abcdefgh", 8);
	vecs[0].iov_base = big; vecs[0].iov_len = 0;
	vecs[1].iov_base = a; vecs[1].iov_len = 4;
	vecs[2].iov_base = c; vecs[2].iov_len = 0;
	vecs[3].iov_base = b; vecs[3].iov_len = 4;
	memset(a, 0, 4); memset(b, 0, 4);
	result = readv_now(fds[0], vecs, 4);
	check(result == 8 && memcmp(a, "abcd", 4) == 0
		&& memcmp(b, "efgh", 4) == 0, "8 bytes for 0+4+0+4", "returns 8",
		result);
	drain(fds[0]);

	put(fds[1], "abcd", 4);
	result = readv_now(fds[0], vecs, 4);
	check(result == 4, "4 bytes for 0+4+0+4", "returns 4 at once", result);
	drain(fds[0]);

	// only empty buffers: nothing to do, also with nothing to read
	vecs[1].iov_len = 0;
	vecs[3].iov_len = 0;
	result = readv_now(fds[0], vecs, 4);
	check(result == 0, "empty buffers only", "returns 0 at once", result);

	// a buffer that wraps around the end of the kernel's ring buffer
	// (64 KiB): move the read and write positions close to its end first
	size_t moved = 0;
	while (moved < 65536 - 6) {
		size_t chunk = 65536 - 6 - moved;
		if (chunk > 4096)
			chunk = 4096;
		put(fds[1], sData, chunk);
		if (read(fds[0], sData + 4096, chunk) != (ssize_t)chunk) {
			perror("read");
			exit(2);
		}
		moved += chunk;
	}
	put(fds[1], "0123456789ab", 12);
	char six[6];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = six; vecs[1].iov_len = 6;
	vecs[2].iov_base = big; vecs[2].iov_len = 50;
	result = readv_now(fds[0], vecs, 3);
	check(result == 12 && memcmp(a, "0123", 4) == 0
		&& memcmp(six, "456789", 6) == 0 && memcmp(big, "ab", 2) == 0,
		"12 bytes around the end of the ring buffer", "returns them", result);

	close(fds[0]);
	close(fds[1]);
}


static void
test_end_of_file(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);

	char a[4], b[4];
	struct iovec vecs[2];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;

	put(fds[1], "abcd", 4);
	close(fds[1]);

	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == 4, "writer gone, 4 bytes for 4+4", "returns 4", result);
	result = readv_now(fds[0], vecs, 2);
	check(result == 0, "writer gone, nothing left", "returns 0", result);

	close(fds[0]);
}


static void
test_non_blocking(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

	char a[4], b[4];
	struct iovec vecs[2];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;

	errno = 0;
	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == -1 && errno == EAGAIN, "non-blocking, empty",
		"fails with EAGAIN", result);

	put(fds[1], "abcd", 4);
	result = readv_now(fds[0], vecs, 2);
	check(result == 4, "non-blocking, 4 bytes for 4+4", "returns 4", result);

	put(fds[1], "abcdefgh", 8);
	result = readv_now(fds[0], vecs, 2);
	check(result == 8, "non-blocking, 8 bytes for 4+4", "returns 8", result);

	close(fds[0]);
	close(fds[1]);
}


/* An empty pipe: readv() waits, and returns when the first data come. */
static void
test_waits(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);

	pid_t child = fork();
	if (child == 0) {
		close(fds[0]);
		usleep(300000);
		put(fds[1], "abcdef", 6);
		usleep(300000);
		_exit(0);
	}

	char a[4], b[4];
	struct iovec vecs[2];
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = b; vecs[1].iov_len = 4;

	memset(a, 0, 4); memset(b, 0, 4);
	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == 6 && memcmp(a, "abcd", 4) == 0 && memcmp(b, "ef", 2) == 0,
		"empty, 6 bytes written later", "waits and returns 6", result);

	close(fds[1]);
	result = readv_now(fds[0], vecs, 2);
	check(result == 0, "empty, writer exits", "waits and returns 0", result);

	int status;
	waitpid(child, &status, 0);
	close(fds[0]);
}


/*	Only empty buffers, while another reader waits for data on the empty
	pipe: there is nothing to read into, so readv() returns 0 at once instead
	of waiting for its turn behind that reader.
*/
static void
test_empty_behind_reader(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);

	pid_t child = fork();
	if (child == 0) {
		close(fds[1]);
		char byte;
		read(fds[0], &byte, 1);
		_exit(0);
	}

	// let the other reader get into its read()
	usleep(500000);

	char a[4];
	struct iovec vecs[2];
	vecs[0].iov_base = a; vecs[0].iov_len = 0;
	vecs[1].iov_base = a; vecs[1].iov_len = 0;
	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == 0, "empty buffers only, behind a waiting reader",
		"returns 0 at once", result);

	put(fds[1], "x", 1);
	int status;
	waitpid(child, &status, 0);
	close(fds[0]);
	close(fds[1]);
}


/* A buffer that cannot be written to. */
static void
test_fault(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);

	char* page = (char*)mmap(NULL, 2 * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	munmap(page + B_PAGE_SIZE, B_PAGE_SIZE);
	char* bad = page + B_PAGE_SIZE;

	char a[4];
	struct iovec vecs[2];

	put(fds[1], "abcdefgh", 8);
	vecs[0].iov_base = a; vecs[0].iov_len = 4;
	vecs[1].iov_base = bad; vecs[1].iov_len = 4;
	memset(a, 0, 4);
	ssize_t result = readv_now(fds[0], vecs, 2);
	check(result == 4 && memcmp(a, "abcd", 4) == 0,
		"good buffer, then a bad one", "returns 4", result);
	drain(fds[0]);

	put(fds[1], "abcdefgh", 8);
	vecs[0].iov_base = bad; vecs[0].iov_len = 4;
	vecs[1].iov_base = a; vecs[1].iov_len = 4;
	errno = 0;
	result = readv_now(fds[0], vecs, 2);
	check(result == -1 && errno == EFAULT, "bad buffer first",
		"fails with EFAULT", result);

	munmap(page, B_PAGE_SIZE);
	close(fds[0]);
	close(fds[1]);
}


/*	Two readers, records of 8 bytes written in one piece each: every readv()
	for 4+4 bytes must return one whole record, not the half of one and the
	half of another.
*/
static void
test_two_readers(bool fifo)
{
	const int kRecords = 20000;
	int fds[2];
	open_pair(fifo, fds);
	int report[2];
	if (pipe(report) != 0) {
		perror("pipe");
		exit(2);
	}

	pid_t readers[2];
	for (int i = 0; i < 2; i++) {
		readers[i] = fork();
		if (readers[i] == 0) {
			close(fds[1]);
			close(report[0]);
			int counts[3] = { 0, 0, 0 };
				// records, torn, short
			while (true) {
				unsigned int first = 0, second = 0;
				struct iovec vecs[2];
				vecs[0].iov_base = &first; vecs[0].iov_len = 4;
				vecs[1].iov_base = &second; vecs[1].iov_len = 4;
				ssize_t bytes = readv(fds[0], vecs, 2);
				if (bytes <= 0)
					break;
				if (bytes != 8)
					counts[2]++;
				else if (second != ~first)
					counts[1]++;
				else
					counts[0]++;
			}
			write(report[1], counts, sizeof(counts));
			_exit(0);
		}
	}

	pid_t writer = fork();
	if (writer == 0) {
		close(fds[0]);
		for (int i = 0; i < kRecords; i++) {
			unsigned int record[2];
			record[0] = i;
			record[1] = ~(unsigned int)i;
			if (write(fds[1], record, 8) != 8)
				_exit(1);
		}
		_exit(0);
	}

	close(fds[0]);
	close(fds[1]);
	close(report[1]);

	int total[3] = { 0, 0, 0 };
	for (int i = 0; i < 2; i++) {
		int counts[3] = { 0, 0, 0 };
		if (read(report[0], counts, sizeof(counts)) != sizeof(counts))
			check(false, "two readers", "a reader reports", i);
		for (int k = 0; k < 3; k++)
			total[k] += counts[k];
	}

	int status;
	waitpid(writer, &status, 0);
	waitpid(readers[0], &status, 0);
	waitpid(readers[1], &status, 0);
	close(report[0]);

	check(total[1] == 0, "two readers", "no readv() got halves of two records",
		total[1]);
	check(total[2] == 0, "two readers", "no readv() got less than a record",
		total[2]);
	check(total[0] == kRecords, "two readers", "all records arrived",
		total[0]);
}


/*	A known stream of bytes, written in pieces of any size and read with
	buffers of any size, arrives complete and in order.
*/
static void
test_stream(bool fifo)
{
	const size_t kTotal = 4 * 1024 * 1024;
	int fds[2];
	open_pair(fifo, fds);

	pid_t writer = fork();
	if (writer == 0) {
		close(fds[0]);
		srand(1);
		size_t done = 0;
		static char buffer[20000];
		while (done < kTotal) {
			size_t size = 1 + rand() % sizeof(buffer);
			if (size > kTotal - done)
				size = kTotal - done;
			for (size_t i = 0; i < size; i++)
				buffer[i] = (char)((done + i) * 7 + ((done + i) >> 8));
			size_t written = 0;
			while (written < size) {
				ssize_t bytes = write(fds[1], buffer + written, size - written);
				if (bytes <= 0)
					_exit(1);
				written += bytes;
			}
			done += size;
		}
		_exit(0);
	}
	close(fds[1]);

	srand(2);
	size_t done = 0;
	long wrong = 0;
	static char buffers[5][9000];
	while (true) {
		struct iovec vecs[5];
		int count = 1 + rand() % 5;
		for (int i = 0; i < count; i++) {
			vecs[i].iov_base = buffers[i];
			vecs[i].iov_len = rand() % 4 == 0 ? 0 : 1 + rand() % 9000;
		}
		vecs[count - 1].iov_len = 1 + rand() % 9000;
			// not only empty ones: that returns 0 as the end does
		ssize_t bytes = readv(fds[0], vecs, count);
		if (bytes <= 0)
			break;
		size_t left = bytes;
		for (int i = 0; i < count && left > 0; i++) {
			size_t size = vecs[i].iov_len < left ? vecs[i].iov_len : left;
			for (size_t k = 0; k < size; k++) {
				if (buffers[i][k] != (char)((done + k) * 7 + ((done + k) >> 8)))
					wrong++;
			}
			done += size;
			left -= size;
		}
	}
	check(done == kTotal, "stream", "all bytes arrived", (long)done);
	check(wrong == 0, "stream", "all bytes are the ones written", wrong);

	int status;
	waitpid(writer, &status, 0);
	close(fds[0]);
}


int
main()
{
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = alarm_handler;
		// no SA_RESTART: the alarm ends a readv() that waits
	sigaction(SIGALRM, &action, NULL);

	for (int fifo = 0; fifo < 2; fifo++) {
		sKind = fifo ? "FIFO" : "pipe";
		test_available(fifo);
		test_end_of_file(fifo);
		test_non_blocking(fifo);
		test_waits(fifo);
		test_empty_behind_reader(fifo);
		test_fault(fifo);
		test_two_readers(fifo);
		test_stream(fifo);
	}

	printf("pipe_readv_test: %d checks, %d failed\n", sChecks, sFailures);
	return sFailures == 0 ? 0 : 1;
}

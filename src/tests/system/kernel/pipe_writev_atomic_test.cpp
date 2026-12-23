/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*
 * writev() to a pipe or FIFO is one write: if all its buffers together are
 * not larger than PIPE_BUF, their bytes are not mixed with those of other
 * writers, and a non-blocking descriptor takes all of them or none (POSIX,
 * write()). It used to be a write per buffer.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


#define WRITERS		4

static const char* sKind;
static int sChecks;
static int sFailures;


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
	snprintf(path, sizeof(path), "/tmp/pipe_writev_test.%d", (int)getpid());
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


static ssize_t
read_all(int fd, char* buffer, size_t size)
{
	size_t done = 0;
	while (done < size) {
		ssize_t bytes = read(fd, buffer + done, size - done);
		if (bytes < 0)
			return -1;
		if (bytes == 0)
			break;
		done += bytes;
	}
	return done;
}


/*	Several writers write records of recordSize bytes, each with one
	writev() of three buffers, all bytes of a record being the writer's
	letter. The reader must find whole records only.
*/
static void
test_writers(bool fifo, size_t recordSize, int records)
{
	char test[64];
	snprintf(test, sizeof(test), "%d writers, records of %lu", WRITERS,
		(unsigned long)recordSize);

	int fds[2];
	open_pair(fifo, fds);

	pid_t writers[WRITERS];
	for (int w = 0; w < WRITERS; w++) {
		writers[w] = fork();
		if (writers[w] == 0) {
			close(fds[0]);
			static char record[PIPE_BUF];
			memset(record, 'A' + w, sizeof(record));
			struct iovec vecs[4];
			vecs[0].iov_base = record;
			vecs[0].iov_len = recordSize / 4;
			vecs[1].iov_base = record + recordSize / 4;
			vecs[1].iov_len = 0;
			vecs[2].iov_base = record + recordSize / 4;
			vecs[2].iov_len = recordSize / 2;
			vecs[3].iov_base = record + recordSize / 4 + recordSize / 2;
			vecs[3].iov_len = recordSize - recordSize / 4 - recordSize / 2;
			for (int i = 0; i < records; i++) {
				if (writev(fds[1], vecs, 4) != (ssize_t)recordSize)
					_exit(1);
			}
			_exit(0);
		}
	}
	close(fds[1]);

	static char record[PIPE_BUF];
	long whole = 0;
	long mixed = 0;
	long partial = 0;
	int round = 0;
	while (true) {
		ssize_t bytes = read_all(fds[0], record, recordSize);
		if (bytes <= 0)
			break;
		if ((size_t)bytes != recordSize) {
			partial++;
			break;
		}
		bool same = true;
		for (size_t i = 1; i < recordSize; i++) {
			if (record[i] != record[0]) {
				same = false;
				break;
			}
		}
		if (same)
			whole++;
		else
			mixed++;
		// let the pipe fill up now and then, so that writers have to wait
		if (++round % 64 == 0)
			usleep(2000);
	}

	long failedWriters = 0;
	for (int w = 0; w < WRITERS; w++) {
		int status;
		waitpid(writers[w], &status, 0);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			failedWriters++;
	}
	close(fds[0]);

	check(mixed == 0, test, "no record has bytes of two writers", mixed);
	check(partial == 0, test, "the stream ends with a whole record", partial);
	check(whole == (long)WRITERS * records, test, "all records arrived",
		whole);
	check(failedWriters == 0, test, "every writev() wrote a whole record",
		failedWriters);
}


/*	A non-blocking writev() of at most PIPE_BUF bytes writes all or nothing. */
static void
test_non_blocking(bool fifo)
{
	int fds[2];
	open_pair(fifo, fds);
	fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);

	// fill the pipe, then make room for 1000 bytes
	static char buffer[PIPE_BUF];
	memset(buffer, 'x', sizeof(buffer));
	long filled = 0;
	while (true) {
		ssize_t bytes = write(fds[1], buffer, 1);
		if (bytes != 1)
			break;
		filled++;
	}
	check(filled > 2000, "non-blocking", "the pipe took some bytes", filled);
	if (read_all(fds[0], buffer, 1000) != 1000) {
		perror("read");
		exit(2);
	}

	// 600 + 600 bytes do not fit: nothing must be written
	memset(buffer, 'y', sizeof(buffer));
	struct iovec vecs[2];
	vecs[0].iov_base = buffer; vecs[0].iov_len = 600;
	vecs[1].iov_base = buffer + 600; vecs[1].iov_len = 600;
	errno = 0;
	ssize_t result = writev(fds[1], vecs, 2);
	check(result == -1 && errno == EAGAIN, "non-blocking, 600+600 into 1000",
		"fails with EAGAIN", result);

	int available = -1;
	ioctl(fds[0], FIONREAD, &available);
	check(available == filled - 1000, "non-blocking, 600+600 into 1000",
		"nothing was written", available);

	// 600 + 400 do
	vecs[1].iov_len = 400;
	result = writev(fds[1], vecs, 2);
	check(result == 1000, "non-blocking, 600+400 into 1000", "returns 1000",
		result);

	close(fds[0]);
	close(fds[1]);
}


/*	More than PIPE_BUF: need not be atomic, but all of it is written, and in
	order.
*/
static void
test_large(bool fifo)
{
	const size_t kSize = 3 * 65536 + 123;
	int fds[2];
	open_pair(fifo, fds);

	char* data = (char*)malloc(kSize);
	char* back = (char*)malloc(kSize);
	if (data == NULL || back == NULL)
		exit(2);
	for (size_t i = 0; i < kSize; i++)
		data[i] = (char)(i * 13 + (i >> 9));

	pid_t reader = fork();
	if (reader == 0) {
		close(fds[1]);
		ssize_t bytes = read_all(fds[0], back, kSize + 1);
		_exit(bytes == (ssize_t)kSize && memcmp(data, back, kSize) == 0
			? 0 : 1);
	}
	close(fds[0]);

	struct iovec vecs[5];
	vecs[0].iov_base = data; vecs[0].iov_len = 10;
	vecs[1].iov_base = data + 10; vecs[1].iov_len = 5000;
	vecs[2].iov_base = data + 5010; vecs[2].iov_len = 0;
	vecs[3].iov_base = data + 5010; vecs[3].iov_len = 100000;
	vecs[4].iov_base = data + 105010; vecs[4].iov_len = kSize - 105010;
	ssize_t result = writev(fds[1], vecs, 5);
	check(result == (ssize_t)kSize, "large", "all bytes are written", result);
	close(fds[1]);

	int status = -1;
	waitpid(reader, &status, 0);
	check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "large",
		"the reader got the same bytes", status);

	free(data);
	free(back);
}


static void
test_fault_and_no_reader(bool fifo)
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
	memset(page, 'g', B_PAGE_SIZE);

	char buffer[256];
	struct iovec vecs[2];
	vecs[0].iov_base = page; vecs[0].iov_len = 100;
	vecs[1].iov_base = bad; vecs[1].iov_len = 100;
	ssize_t result = writev(fds[1], vecs, 2);
	check(result == 100, "good buffer, then a bad one", "returns 100",
		result);
	int available = -1;
	ioctl(fds[0], FIONREAD, &available);
	check(available == 100, "good buffer, then a bad one",
		"100 bytes are in the pipe", available);
	read_all(fds[0], buffer, 100);

	vecs[0].iov_base = bad;
	vecs[1].iov_base = page;
	errno = 0;
	result = writev(fds[1], vecs, 2);
	check(result == -1 && errno == EFAULT, "bad buffer first",
		"fails with EFAULT", result);
	available = -1;
	ioctl(fds[0], FIONREAD, &available);
	check(available == 0, "bad buffer first", "nothing is in the pipe",
		available);

	// only empty buffers
	vecs[0].iov_base = page; vecs[0].iov_len = 0;
	vecs[1].iov_base = bad; vecs[1].iov_len = 0;
	result = writev(fds[1], vecs, 2);
	check(result == 0, "empty buffers only", "returns 0", result);

	// no reader
	close(fds[0]);
	signal(SIGPIPE, SIG_IGN);
	vecs[0].iov_base = page; vecs[0].iov_len = 100;
	vecs[1].iov_base = page + 100; vecs[1].iov_len = 100;
	errno = 0;
	result = writev(fds[1], vecs, 2);
	check(result == -1 && errno == EPIPE, "no reader", "fails with EPIPE",
		result);
	signal(SIGPIPE, SIG_DFL);

	munmap(page, B_PAGE_SIZE);
	close(fds[1]);
}


int
main()
{
	for (int fifo = 0; fifo < 2; fifo++) {
		sKind = fifo ? "FIFO" : "pipe";
		test_writers(fifo, PIPE_BUF, 3000);
		test_writers(fifo, 1000, 10000);
		test_writers(fifo, 12, 20000);
		test_non_blocking(fifo);
		test_large(fifo);
		test_fault_and_no_reader(fifo);
	}

	printf("pipe_writev_atomic_test: %d checks, %d failed\n", sChecks,
		sFailures);
	return sFailures == 0 ? 0 : 1;
}

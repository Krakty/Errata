/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests POSIX asynchronous I/O: aio_read(), aio_write(), aio_fsync(),
	aio_error(), aio_return(), aio_suspend(), aio_cancel() and lio_listio(),
	with SIGEV_NONE, SIGEV_SIGNAL and SIGEV_THREAD notification.

	Usage: aio_test [directory]
	The test files are created in the directory, /tmp by default. Exits 0
	when every check passed.
*/


#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


static int sFailures;
static char sPath[PATH_MAX];

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			fprintf(stderr, "%s:%d: check failed: %s (errno %s)\n", \
				__func__, __LINE__, #condition, strerror(errno)); \
			sFailures++; \
		} \
	} while (false)


static int
open_test_file(const char* name, int flags)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/aio_test.%d.%s", sPath, (int)getpid(),
		name);
	int fd = open(path, flags | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		fprintf(stderr, "cannot create %s: %s\n", path, strerror(errno));
		exit(1);
	}
	unlink(path);
	return fd;
}


static void
init_cb(struct aiocb* cb, int fd, void* buffer, size_t size, off_t offset)
{
	memset(cb, 0, sizeof(*cb));
	cb->aio_fildes = fd;
	cb->aio_buf = buffer;
	cb->aio_nbytes = size;
	cb->aio_offset = offset;
	cb->aio_sigevent.sigev_notify = SIGEV_NONE;
}


static int
wait_for(struct aiocb* cb)
{
	const struct aiocb* list[1] = { cb };
	while (aio_error(cb) == EINPROGRESS) {
		if (aio_suspend(list, 1, NULL) != 0 && errno != EINTR)
			return -1;
	}
	return aio_error(cb);
}


static void
test_sysconf(void)
{
	CHECK(sysconf(_SC_ASYNCHRONOUS_IO) >= 200112L);
	CHECK(sysconf(_SC_AIO_LISTIO_MAX) >= _POSIX_AIO_LISTIO_MAX);
	CHECK(sysconf(_SC_AIO_MAX) >= _POSIX_AIO_MAX);
}


static void
test_read_write(void)
{
	enum { kCount = 256, kBlock = 4096 };
	int fd = open_test_file("rw", O_RDWR);
	static char data[kCount][kBlock];
	static char back[kCount][kBlock];
	static struct aiocb cbs[kCount];

	for (int i = 0; i < kCount; i++) {
		memset(data[i], 'a' + i % 26, kBlock);
		snprintf(data[i], 16, "block %d", i);
		init_cb(&cbs[i], fd, data[i], kBlock, (off_t)i * kBlock);
		CHECK(aio_write(&cbs[i]) == 0);
	}
	for (int i = 0; i < kCount; i++) {
		CHECK(wait_for(&cbs[i]) == 0);
		CHECK(aio_return(&cbs[i]) == kBlock);
	}

	for (int i = 0; i < kCount; i++) {
		init_cb(&cbs[i], fd, back[i], kBlock, (off_t)i * kBlock);
		CHECK(aio_read(&cbs[i]) == 0);
	}
	for (int i = 0; i < kCount; i++) {
		CHECK(wait_for(&cbs[i]) == 0);
		CHECK(aio_return(&cbs[i]) == kBlock);
		CHECK(memcmp(data[i], back[i], kBlock) == 0);
	}

	// reading at the end of the file returns 0
	init_cb(&cbs[0], fd, back[0], kBlock, (off_t)kCount * kBlock);
	CHECK(aio_read(&cbs[0]) == 0);
	CHECK(wait_for(&cbs[0]) == 0);
	CHECK(aio_return(&cbs[0]) == 0);

	close(fd);
}


static void
test_status(void)
{
	char buffer[64] = "status";
	struct aiocb cb;
	int fd = open_test_file("status", O_RDWR);

	// unknown aiocbs
	memset(&cb, 0, sizeof(cb));
	CHECK(aio_error(&cb) == EINVAL);
	errno = 0;
	CHECK(aio_return(&cb) == -1 && errno == EINVAL);

	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	CHECK(aio_write(&cb) == 0);
	CHECK(wait_for(&cb) == 0);
	CHECK(aio_return(&cb) == (ssize_t)sizeof(buffer));
	// the result can be retrieved only once
	errno = 0;
	CHECK(aio_return(&cb) == -1 && errno == EINVAL);

	// a bad descriptor is reported through the aiocb
	init_cb(&cb, -1, buffer, sizeof(buffer), 0);
	CHECK(aio_read(&cb) == 0);
	CHECK(wait_for(&cb) == EBADF);
	CHECK(aio_return(&cb) == -1);

	// invalid requests are refused at once
	init_cb(&cb, fd, buffer, sizeof(buffer), -1);
	errno = 0;
	CHECK(aio_read(&cb) == -1 && errno == EINVAL);
	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	cb.aio_reqprio = -1;
	errno = 0;
	CHECK(aio_write(&cb) == -1 && errno == EINVAL);
	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	cb.aio_sigevent.sigev_notify = 12345;
	errno = 0;
	CHECK(aio_write(&cb) == -1 && errno == EINVAL);
	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	errno = 0;
	CHECK(aio_fsync(12345, &cb) == -1 && errno == EINVAL);

	// a read-only descriptor cannot be written, nor synced
	int readOnly = open("/dev/null", O_RDONLY);
	init_cb(&cb, readOnly, buffer, sizeof(buffer), 0);
	CHECK(aio_write(&cb) == 0);
	CHECK(wait_for(&cb) == EBADF);
	init_cb(&cb, readOnly, NULL, 0, 0);
	errno = 0;
	CHECK(aio_fsync(O_SYNC, &cb) == -1 && errno == EBADF);
	close(readOnly);

	close(fd);
}


static void
test_fsync(void)
{
	enum { kCount = 64, kBlock = 65536 };
	static char data[kBlock];
	static struct aiocb cbs[kCount];
	struct aiocb syncCB;
	int fd = open_test_file("fsync", O_RDWR);

	memset(data, 'f', sizeof(data));
	for (int i = 0; i < kCount; i++) {
		init_cb(&cbs[i], fd, data, kBlock, (off_t)i * kBlock);
		CHECK(aio_write(&cbs[i]) == 0);
	}

	init_cb(&syncCB, fd, NULL, 0, 0);
	CHECK(aio_fsync(O_SYNC, &syncCB) == 0);
	CHECK(wait_for(&syncCB) == 0);
	CHECK(aio_return(&syncCB) == 0);

	// everything queued before the fsync must have completed
	for (int i = 0; i < kCount; i++) {
		CHECK(aio_error(&cbs[i]) == 0);
		CHECK(aio_return(&cbs[i]) == kBlock);
	}

	init_cb(&syncCB, fd, NULL, 0, 0);
	CHECK(aio_fsync(O_DSYNC, &syncCB) == 0);
	CHECK(wait_for(&syncCB) == 0);

	close(fd);
}


static void
test_append_order(void)
{
	enum { kCount = 200 };
	static char records[kCount][16];
	static struct aiocb cbs[kCount];
	int fd = open_test_file("append", O_RDWR | O_APPEND);

	for (int i = 0; i < kCount; i++) {
		snprintf(records[i], sizeof(records[i]), "%015d", i);
		init_cb(&cbs[i], fd, records[i], 16, 0);
		CHECK(aio_write(&cbs[i]) == 0);
	}
	for (int i = 0; i < kCount; i++)
		CHECK(wait_for(&cbs[i]) == 0 && aio_return(&cbs[i]) == 16);

	char buffer[16];
	for (int i = 0; i < kCount; i++) {
		CHECK(pread(fd, buffer, 16, (off_t)i * 16) == 16);
		CHECK(memcmp(buffer, records[i], 16) == 0);
	}

	close(fd);
}


static void
alarm_handler(int signal)
{
	(void)signal;
}


static void
test_suspend(void)
{
	int pipes[2];
	char buffer[16];
	struct aiocb cb;
	CHECK(pipe(pipes) == 0);

	init_cb(&cb, pipes[0], buffer, sizeof(buffer), 0);
	CHECK(aio_read(&cb) == 0);
	CHECK(aio_error(&cb) == EINPROGRESS);

	const struct aiocb* list[3] = { NULL, &cb, NULL };

	// timeout
	struct timespec timeout = { 0, 50000000 };
	errno = 0;
	CHECK(aio_suspend(list, 3, &timeout) == -1 && errno == EAGAIN);
	timeout.tv_nsec = 0;
	errno = 0;
	CHECK(aio_suspend(list, 3, &timeout) == -1 && errno == EAGAIN);

	// interruption
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = alarm_handler;
	sigaction(SIGALRM, &action, NULL);
	ualarm(100000, 0);
	errno = 0;
	CHECK(aio_suspend(list, 3, NULL) == -1 && errno == EINTR);

	// completion
	CHECK(write(pipes[1], "hello", 5) == 5);
	CHECK(aio_suspend(list, 3, NULL) == 0);
	CHECK(aio_error(&cb) == 0);
	CHECK(aio_return(&cb) == 5);
	CHECK(memcmp(buffer, "hello", 5) == 0);

	// a completed entry makes it return at once
	timeout.tv_nsec = 0;
	CHECK(aio_suspend(list, 3, &timeout) == 0);

	close(pipes[0]);
	close(pipes[1]);
}


static void
test_cancel(void)
{
	int pipes[2];
	char buffer1[16];
	char buffer2[16];
	struct aiocb cb1;
	struct aiocb cb2;
	CHECK(pipe(pipes) == 0);

	// The first read blocks in a worker; the second one is queued behind it,
	// since operations on a pipe are serialized.
	init_cb(&cb1, pipes[0], buffer1, sizeof(buffer1), 0);
	init_cb(&cb2, pipes[0], buffer2, sizeof(buffer2), 0);
	CHECK(aio_read(&cb1) == 0);
	CHECK(aio_read(&cb2) == 0);
	usleep(50000);

	CHECK(aio_cancel(pipes[0], &cb2) == AIO_CANCELED);
	CHECK(aio_error(&cb2) == ECANCELED);
	CHECK(aio_return(&cb2) == -1);

	CHECK(aio_cancel(pipes[0], NULL) == AIO_NOTCANCELED);
	CHECK(aio_error(&cb1) == EINPROGRESS);

	CHECK(write(pipes[1], "x", 1) == 1);
	CHECK(wait_for(&cb1) == 0);
	CHECK(aio_return(&cb1) == 1);

	CHECK(aio_cancel(pipes[0], NULL) == AIO_ALLDONE);
	CHECK(aio_cancel(pipes[0], &cb1) == AIO_ALLDONE);

	errno = 0;
	CHECK(aio_cancel(-1, NULL) == -1 && errno == EBADF);

	close(pipes[0]);
	close(pipes[1]);
}


static atomic_int sSignalCount;
static atomic_int sSignalCode;
static atomic_long sSignalValue;


static void
signal_action(int signal, siginfo_t* info, void* context)
{
	(void)signal;
	(void)context;
	atomic_store(&sSignalCode, info->si_code);
	atomic_store(&sSignalValue, (long)info->si_value.sival_int);
	atomic_fetch_add(&sSignalCount, 1);
}


static atomic_int sThreadCount;
static atomic_long sThreadValue;


static void
thread_notify(union sigval value)
{
	atomic_store(&sThreadValue, (long)value.sival_int);
	atomic_fetch_add(&sThreadCount, 1);
}


static bool
wait_until(atomic_int* counter, int value)
{
	for (int i = 0; i < 500; i++) {
		if (atomic_load(counter) >= value)
			return true;
		usleep(10000);
	}
	return false;
}


static void
test_notification(void)
{
	char buffer[512];
	struct aiocb cb;
	int fd = open_test_file("notify", O_RDWR);
	memset(buffer, 'n', sizeof(buffer));

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = signal_action;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGRTMIN, &action, NULL);

	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
	cb.aio_sigevent.sigev_signo = SIGRTMIN;
	cb.aio_sigevent.sigev_value.sival_int = 4711;
	CHECK(aio_write(&cb) == 0);
	CHECK(wait_until(&sSignalCount, 1));
	CHECK(atomic_load(&sSignalCode) == SI_ASYNCIO);
	CHECK(atomic_load(&sSignalValue) == 4711);
	CHECK(aio_error(&cb) == 0);
	CHECK(aio_return(&cb) == (ssize_t)sizeof(buffer));

	init_cb(&cb, fd, buffer, sizeof(buffer), 0);
	cb.aio_sigevent.sigev_notify = SIGEV_THREAD;
	cb.aio_sigevent.sigev_notify_function = thread_notify;
	cb.aio_sigevent.sigev_value.sival_int = 1234;
	CHECK(aio_read(&cb) == 0);
	CHECK(wait_until(&sThreadCount, 1));
	CHECK(atomic_load(&sThreadValue) == 1234);
	CHECK(aio_error(&cb) == 0);

	// canceled operations notify as well
	int pipes[2];
	char byte;
	struct aiocb blocker;
	CHECK(pipe(pipes) == 0);
	init_cb(&blocker, pipes[0], &byte, 1, 0);
	init_cb(&cb, pipes[0], &byte, 1, 0);
	cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
	cb.aio_sigevent.sigev_signo = SIGRTMIN;
	cb.aio_sigevent.sigev_value.sival_int = 99;
	CHECK(aio_read(&blocker) == 0);
	CHECK(aio_read(&cb) == 0);
	usleep(50000);
	CHECK(aio_cancel(pipes[0], &cb) == AIO_CANCELED);
	CHECK(wait_until(&sSignalCount, 2));
	CHECK(atomic_load(&sSignalValue) == 99);
	CHECK(write(pipes[1], "z", 1) == 1);
	CHECK(wait_for(&blocker) == 0);
	close(pipes[0]);
	close(pipes[1]);

	close(fd);
}


static void
test_listio(void)
{
	enum { kCount = 32, kBlock = 1024 };
	static char data[kCount][kBlock];
	static char back[kCount][kBlock];
	static struct aiocb cbs[kCount];
	struct aiocb* list[kCount + 2];
	int fd = open_test_file("listio", O_RDWR);

	for (int i = 0; i < kCount; i++) {
		memset(data[i], 'A' + i % 26, kBlock);
		init_cb(&cbs[i], fd, data[i], kBlock, (off_t)i * kBlock);
		cbs[i].aio_lio_opcode = LIO_WRITE;
		list[i] = &cbs[i];
	}
	struct aiocb nop;
	init_cb(&nop, fd, NULL, 0, 0);
	nop.aio_lio_opcode = LIO_NOP;
	list[kCount] = &nop;
	list[kCount + 1] = NULL;

	CHECK(lio_listio(LIO_WAIT, list, kCount + 2, NULL) == 0);
	for (int i = 0; i < kCount; i++) {
		CHECK(aio_error(&cbs[i]) == 0);
		CHECK(aio_return(&cbs[i]) == kBlock);
	}

	// LIO_NOWAIT with a signal for the whole list
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = signal_action;
	action.sa_flags = SA_SIGINFO;
	sigaction(SIGRTMIN + 1, &action, NULL);

	for (int i = 0; i < kCount; i++) {
		init_cb(&cbs[i], fd, back[i], kBlock, (off_t)i * kBlock);
		cbs[i].aio_lio_opcode = LIO_READ;
	}
	struct sigevent event;
	memset(&event, 0, sizeof(event));
	event.sigev_notify = SIGEV_SIGNAL;
	event.sigev_signo = SIGRTMIN + 1;
	event.sigev_value.sival_int = 555;
	int before = atomic_load(&sSignalCount);
	CHECK(lio_listio(LIO_NOWAIT, list, kCount, &event) == 0);
	CHECK(wait_until(&sSignalCount, before + 1));
	CHECK(atomic_load(&sSignalValue) == 555);
	for (int i = 0; i < kCount; i++) {
		CHECK(aio_error(&cbs[i]) == 0);
		CHECK(aio_return(&cbs[i]) == kBlock);
		CHECK(memcmp(data[i], back[i], kBlock) == 0);
	}

	// a failing entry makes the call fail with EIO
	init_cb(&cbs[0], fd, back[0], kBlock, 0);
	cbs[0].aio_lio_opcode = LIO_READ;
	init_cb(&cbs[1], -1, back[1], kBlock, 0);
	cbs[1].aio_lio_opcode = LIO_READ;
	errno = 0;
	CHECK(lio_listio(LIO_WAIT, list, 2, NULL) == -1 && errno == EIO);
	CHECK(aio_error(&cbs[0]) == 0);
	CHECK(aio_error(&cbs[1]) == EBADF);

	// so does an unknown opcode
	init_cb(&cbs[0], fd, back[0], kBlock, 0);
	cbs[0].aio_lio_opcode = LIO_READ;
	init_cb(&cbs[1], fd, back[1], kBlock, 0);
	cbs[1].aio_lio_opcode = 12345;
	errno = 0;
	CHECK(lio_listio(LIO_WAIT, list, 2, NULL) == -1 && errno == EIO);
	CHECK(aio_error(&cbs[0]) == 0);
	CHECK(aio_error(&cbs[1]) == EINVAL);

	errno = 0;
	CHECK(lio_listio(12345, list, 1, NULL) == -1 && errno == EINVAL);
	errno = 0;
	CHECK(lio_listio(LIO_WAIT, list, AIO_LISTIO_MAX + 1, NULL) == -1
		&& errno == EINVAL);

	close(fd);
}


static void
test_fork(void)
{
	int pipes[2];
	char byte;
	struct aiocb cb;
	CHECK(pipe(pipes) == 0);

	// leave an operation outstanding across fork()
	init_cb(&cb, pipes[0], &byte, 1, 0);
	CHECK(aio_read(&cb) == 0);

	pid_t child = fork();
	if (child == 0) {
		char buffer[128];
		struct aiocb childCB;
		int fd = open_test_file("child", O_RDWR);
		memset(buffer, 'c', sizeof(buffer));
		init_cb(&childCB, fd, buffer, sizeof(buffer), 0);
		if (aio_write(&childCB) != 0 || wait_for(&childCB) != 0
			|| aio_return(&childCB) != (ssize_t)sizeof(buffer)) {
			_exit(1);
		}
		_exit(0);
	}

	CHECK(child > 0);
	int status = -1;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	CHECK(write(pipes[1], "p", 1) == 1);
	CHECK(wait_for(&cb) == 0);
	CHECK(aio_return(&cb) == 1);

	close(pipes[0]);
	close(pipes[1]);
}


static void*
stress_thread(void* data)
{
	int fd = *(int*)data;
	enum { kRounds = 50, kDepth = 16, kBlock = 512 };
	char buffers[kDepth][kBlock];
	struct aiocb cbs[kDepth];
	const struct aiocb* list[kDepth];

	for (int round = 0; round < kRounds; round++) {
		for (int i = 0; i < kDepth; i++) {
			init_cb(&cbs[i], fd, buffers[i], kBlock,
				(off_t)((round * kDepth + i) % 1024) * kBlock);
			if ((i & 1) != 0) {
				memset(buffers[i], i, kBlock);
				if (aio_write(&cbs[i]) != 0)
					return (void*)1;
			} else if (aio_read(&cbs[i]) != 0)
				return (void*)1;
			list[i] = &cbs[i];
		}
		for (int i = 0; i < kDepth; i++) {
			while (aio_error(&cbs[i]) == EINPROGRESS)
				aio_suspend(list, kDepth, NULL);
			if (aio_error(&cbs[i]) != 0 || aio_return(&cbs[i]) < 0)
				return (void*)1;
		}
	}
	return NULL;
}


static void
test_stress(void)
{
	enum { kThreads = 8 };
	int fd = open_test_file("stress", O_RDWR);
	CHECK(ftruncate(fd, 1024 * 512) == 0);

	pthread_t threads[kThreads];
	for (int i = 0; i < kThreads; i++)
		CHECK(pthread_create(&threads[i], NULL, stress_thread, &fd) == 0);
	for (int i = 0; i < kThreads; i++) {
		void* result = (void*)1;
		pthread_join(threads[i], &result);
		CHECK(result == NULL);
	}

	close(fd);
}


int
main(int argc, char** argv)
{
	strlcpy(sPath, argc > 1 ? argv[1] : "/tmp", sizeof(sPath));

	test_sysconf();
	test_read_write();
	test_status();
	test_fsync();
	test_append_order();
	test_suspend();
	test_cancel();
	test_notification();
	test_listio();
	test_fork();
	test_stress();

	if (sFailures != 0) {
		printf("aio_test: %d check(s) failed\n", sFailures);
		return 1;
	}

	printf("aio_test: all checks passed\n");
	return 0;
}

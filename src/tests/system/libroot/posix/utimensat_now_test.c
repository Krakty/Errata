/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * utimensat() and futimens() set a time given as UTIME_NOW to the current
 * time, whatever its tv_sec, and leave one given as UTIME_OMIT alone.
 */


#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what, time_t value)
{
	printf("%s: %s (%ld)\n", condition ? "PASS" : "FAIL", what, (long)value);
	if (!condition)
		sFailures++;
}


int
main()
{
	char path[] = "/tmp/utimensat_now_test.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		printf("FAIL: mkstemp()\n");
		return 1;
	}

	struct timespec old[2] = { { 400497753, 0 }, { 400497753, 0 } };
	futimens(fd, old);

	struct stat st;
	time_t now = time(NULL);

	// tv_sec is ignored with UTIME_NOW; libuv, for one, sets it to UTIME_NOW
	struct timespec times[2] = { { 0, UTIME_OMIT }, { UTIME_NOW, UTIME_NOW } };
	check(futimens(fd, times) == 0, "futimens(OMIT, NOW)", 0);
	fstat(fd, &st);
	check(st.st_mtim.tv_sec >= now - 2 && st.st_mtim.tv_sec <= now + 2,
		"modification time is now", st.st_mtim.tv_sec);

	futimens(fd, old);
	struct timespec times2[2] = { { 0, UTIME_NOW }, { 0, UTIME_OMIT } };
	check(utimensat(AT_FDCWD, path, times2, 0) == 0, "utimensat(NOW, OMIT)",
		0);
	fstat(fd, &st);
	check(st.st_mtim.tv_sec == 400497753, "modification time left alone",
		st.st_mtim.tv_sec);

	struct timespec times3[2] = { { 12345, UTIME_NOW }, { 12345, UTIME_NOW } };
	futimens(fd, old);
	check(futimens(fd, times3) == 0, "futimens(NOW, NOW) with a tv_sec", 0);
	fstat(fd, &st);
	check(st.st_mtim.tv_sec >= now - 2 && st.st_mtim.tv_sec <= now + 2,
		"modification time is now", st.st_mtim.tv_sec);

	struct timespec bad[2] = { { 0, UTIME_OMIT }, { 0, 1000000002 } };
	check(futimens(fd, bad) != 0, "an invalid tv_nsec is refused", 0);

	close(fd);
	unlink(path);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

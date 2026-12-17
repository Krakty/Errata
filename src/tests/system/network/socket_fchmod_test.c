/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * fchmod(), fchown() and futimens() on a socket fail with a POSIX error
 * (EINVAL, as on the BSDs), and chmod() of a bound unix socket's file works.
 */


#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s (%s)\n", condition ? "PASS" : "FAIL", what,
		strerror(errno));
	if (!condition)
		sFailures++;
}


int
main()
{
	struct sockaddr_un address;
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	snprintf(address.sun_path, sizeof(address.sun_path),
		"/tmp/socket_fchmod_test.%d", (int)getpid());

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (bind(fd, (struct sockaddr*)&address, sizeof(address)) != 0) {
		printf("FAIL: bind(): %s\n", strerror(errno));
		return 1;
	}

	errno = 0;
	check(fchmod(fd, 0444) != 0 && errno == EINVAL,
		"fchmod() on a socket fails with EINVAL");
	errno = 0;
	check(fchown(fd, 0, 0) != 0 && errno == EINVAL,
		"fchown() on a socket fails with EINVAL");
	errno = 0;
	check(futimens(fd, NULL) != 0 && errno == EINVAL,
		"futimens() on a socket fails with EINVAL");

	errno = 0;
	struct stat st;
	check(chmod(address.sun_path, 0600) == 0
			&& stat(address.sun_path, &st) == 0 && (st.st_mode & 0777) == 0600,
		"chmod() of the bound socket's file works");

	close(fd);
	unlink(address.sun_path);

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

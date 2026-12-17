/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Without network settings (as in a chroot: no hosts file, no hostname file,
 * no DNS server), gethostname() still gives a name, and "localhost" names
 * still resolve to the loopback addresses (RFC 6761 6.3).
 */


#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(int condition, const char* what)
{
	printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		sFailures++;
}


static void
check_localhost(const char* name, int family, const char* where)
{
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = family;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo* result = NULL;
	int error = getaddrinfo(name, "80", &hints, &result);

	int loopback = result != NULL;
	for (struct addrinfo* info = result; info != NULL; info = info->ai_next) {
		if (info->ai_family == AF_INET) {
			struct sockaddr_in* in = (struct sockaddr_in*)info->ai_addr;
			loopback &= in->sin_addr.s_addr == htonl(INADDR_LOOPBACK)
				&& in->sin_port == htons(80);
		} else if (info->ai_family == AF_INET6) {
			struct sockaddr_in6* in6 = (struct sockaddr_in6*)info->ai_addr;
			loopback &= IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr)
				&& in6->sin6_port == htons(80);
		} else
			loopback = 0;
		if (family != AF_UNSPEC)
			loopback &= info->ai_family == family;
	}
	if (result != NULL)
		freeaddrinfo(result);

	char what[256];
	snprintf(what, sizeof(what), "%s: getaddrinfo(\"%s\", family %d) gives "
		"loopback addresses (%s)", where, name, family,
		error == 0 ? "ok" : gai_strerror(error));
	check(error == 0 && loopback, what);
}


static void
run_checks(const char* where)
{
	check_localhost("localhost", AF_UNSPEC, where);
	check_localhost("localhost", AF_INET, where);
	check_localhost("localhost", AF_INET6, where);
	check_localhost("LocalHost.", AF_INET, where);
	check_localhost("test.localhost", AF_INET, where);

	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	struct addrinfo* result = NULL;
	char what[256];
	snprintf(what, sizeof(what), "%s: \"notlocalhost\" is not taken for a "
		"localhost name", where);
	int error = getaddrinfo("notlocalhost", NULL, &hints, &result);
	int ok = error != 0;
	if (result != NULL) {
		struct sockaddr_in* in = (struct sockaddr_in*)result->ai_addr;
		ok = result->ai_family != AF_INET
			|| in->sin_addr.s_addr != htonl(INADDR_LOOPBACK);
		freeaddrinfo(result);
	}
	check(ok, what);

	char name[256];
	errno = 0;
	int status = gethostname(name, sizeof(name));
	snprintf(what, sizeof(what), "%s: gethostname() gives a name (%s)", where,
		status == 0 ? name : strerror(errno));
	check(status == 0 && name[0] != '\0', what);
}


int
main()
{
	// The chroot comes first, so that nothing the resolver read with the
	// settings is cached in the forked child.
	if (geteuid() != 0) {
		printf("note: not root, cannot test inside a chroot\n");
	} else {
		char directory[] = "/tmp/localhost_test_XXXXXX";
		if (mkdtemp(directory) == NULL) {
			check(0, "create a directory to chroot into");
		} else {
			fflush(stdout);
			pid_t child = fork();
			if (child == 0) {
				if (chroot(directory) != 0 || chdir("/") != 0) {
					printf("FAIL: chroot(): %s\n", strerror(errno));
					fflush(stdout);
					_exit(1);
				}
				run_checks("in an empty chroot");
				fflush(stdout);
				_exit(sFailures == 0 ? 0 : 1);
			}
			int status;
			waitpid(child, &status, 0);
			if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
				sFailures++;
			rmdir(directory);
		}
	}

	run_checks("with settings");

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}

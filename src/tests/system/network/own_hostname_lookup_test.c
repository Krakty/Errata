/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	getaddrinfo() must resolve the machine's own host name (gethostname())
	even when neither the hosts file nor DNS know it, as Java's
	InetAddress.getLocalHost() needs (HaikuPorts #14923): it answers with
	the loopback addresses then, with the host name as canonical name.
	Names that merely contain the host name must still fail.

	Build: gcc -o own_hostname_lookup_test own_hostname_lookup_test.c -lnetwork
	Run on a machine whose host name is not in the hosts file and not in DNS
	(the test says so and skips when the name resolves to something else).
*/

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <unistd.h>


static int sFailures = 0;


static int
is_loopback(const struct addrinfo* info)
{
	if (info->ai_family == AF_INET) {
		const struct sockaddr_in* address
			= (const struct sockaddr_in*)info->ai_addr;
		return address->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
	}
	if (info->ai_family == AF_INET6) {
		const struct sockaddr_in6* address
			= (const struct sockaddr_in6*)info->ai_addr;
		return IN6_IS_ADDR_LOOPBACK(&address->sin6_addr);
	}
	return 0;
}


static void
expect_own(const char* name, int family, const char* canonName)
{
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	struct addrinfo* info;
	int count = 0;
	int error;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = family;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_CANONNAME;
	error = getaddrinfo(name, "80", &hints, &result);
	if (error != 0) {
		printf("FAIL getaddrinfo(\"%s\", family %d): %s\n", name, family,
			gai_strerror(error));
		sFailures++;
		return;
	}

	for (info = result; info != NULL; info = info->ai_next) {
		count++;
		if (!is_loopback(info)
			|| (family != AF_UNSPEC && info->ai_family != family)) {
			printf("FAIL getaddrinfo(\"%s\", family %d): not a loopback "
				"address of the family (%d)\n", name, family,
				info->ai_family);
			sFailures++;
		}
		if (info->ai_family == AF_INET
			&& ntohs(((struct sockaddr_in*)info->ai_addr)->sin_port) != 80) {
			printf("FAIL getaddrinfo(\"%s\"): port not set\n", name);
			sFailures++;
		}
	}
	if (result->ai_canonname == NULL
		|| strcasecmp(result->ai_canonname, canonName) != 0) {
		printf("FAIL getaddrinfo(\"%s\"): canonical name \"%s\"\n", name,
			result->ai_canonname != NULL ? result->ai_canonname : "(null)");
		sFailures++;
	}
	if (count == 0 || (family == AF_UNSPEC && count < 2)) {
		printf("FAIL getaddrinfo(\"%s\", family %d): %d addresses\n", name,
			family, count);
		sFailures++;
	}
	printf("ok   getaddrinfo(\"%s\", family %d): %d loopback address(es), "
		"canonical name \"%s\"\n", name, family, count,
		result->ai_canonname != NULL ? result->ai_canonname : "(null)");
	freeaddrinfo(result);
}


static void
expect_failure(const char* name)
{
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	struct addrinfo* info;
	int error;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	error = getaddrinfo(name, NULL, &hints, &result);
	if (error != 0) {
		printf("ok   getaddrinfo(\"%s\"): %s\n", name, gai_strerror(error));
		return;
	}
	for (info = result; info != NULL; info = info->ai_next) {
		if (is_loopback(info)) {
			printf("FAIL getaddrinfo(\"%s\"): loopback address for a name "
				"that is not the host name\n", name);
			sFailures++;
			break;
		}
	}
	freeaddrinfo(result);
}


int
main()
{
	char hostname[MAXHOSTNAMELEN + 1];
	char name[MAXHOSTNAMELEN + 16];
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	int error;

	if (gethostname(hostname, sizeof(hostname)) != 0 || hostname[0] == '\0') {
		printf("FAIL gethostname()\n");
		return 1;
	}
	hostname[sizeof(hostname) - 1] = '\0';
	printf("host name \"%s\"\n", hostname);

	// If the name is known elsewhere, the lookup must not be changed.
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	error = getaddrinfo(hostname, NULL, &hints, &result);
	if (error == 0 && !is_loopback(result)) {
		printf("SKIP: \"%s\" resolves to a non-loopback address here\n",
			hostname);
		freeaddrinfo(result);
		return 0;
	}
	if (result != NULL)
		freeaddrinfo(result);

	expect_own(hostname, AF_INET, hostname);
	expect_own(hostname, AF_INET6, hostname);
	expect_own(hostname, AF_UNSPEC, hostname);

	// case and a final dot don't matter
	snprintf(name, sizeof(name), "%s.", hostname);
	for (char* c = name; *c != '\0'; c++) {
		if (*c >= 'a' && *c <= 'z')
			*c = *c - 'a' + 'A';
	}
	expect_own(name, AF_INET, name);

	// names that only contain the host name
	snprintf(name, sizeof(name), "%sx", hostname);
	expect_failure(name);
	snprintf(name, sizeof(name), "x%s", hostname);
	expect_failure(name);
	snprintf(name, sizeof(name), "%s.invalid", hostname);
	expect_failure(name);

	if (sFailures != 0) {
		printf("%d failure(s)\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}

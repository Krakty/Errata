/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	getaddrinfo() of numeric addresses with AI_ADDRCONFIG.

	AI_ADDRCONFIG asks for addresses of the families the machine has an
	address of, the loopback (and, for IPv6, link-local addresses) not
	counted. That is meant for name lookups. getaddrinfo() applied it to
	numeric addresses as well, so that "127.0.0.1" could not be resolved
	without an IPv4 address on a network interface, and "::1" not without a
	global IPv6 address: "ping 127.0.0.1" said "cannot resolve 127.0.0.1:
	Temporary failure in name resolution" (ping passes AI_ADDRCONFIG).

	The test does not depend on how the network is configured: every
	numeric address must be returned, with its family, whatever is
	configured. A name that is no address must still fail with
	AI_NUMERICHOST.
	Prints one line per failure; the exit status is 0 when there was none.
*/


#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>


static int sFailures = 0;


static void
check(const char* address, int expectedFamily, int socketType, int flags)
{
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = socketType;
	hints.ai_flags = flags;

	int error = getaddrinfo(address, NULL, &hints, &result);
	if (error != 0 || result == NULL) {
		printf("FAIL: getaddrinfo(\"%s\", socket type %d, flags %#x): %s\n",
			address, socketType, flags,
			error != 0 ? gai_strerror(error) : "no result");
		sFailures++;
	} else if (result->ai_family != expectedFamily
		|| result->ai_next != NULL) {
		printf("FAIL: getaddrinfo(\"%s\", socket type %d, flags %#x): "
			"family %d%s, expected only %d\n", address, socketType, flags,
			result->ai_family, result->ai_next != NULL ? " and more" : "",
			expectedFamily);
		sFailures++;
	}

	if (result != NULL)
		freeaddrinfo(result);
}


int
main(void)
{
	static const struct {
		const char*	address;
		int			family;
	} kAddresses[] = {
		{ "127.0.0.1", AF_INET },
		{ "192.0.2.1", AF_INET },
		{ "::1", AF_INET6 },
		{ "2001:db8::1", AF_INET6 }
	};
	static const int kSocketTypes[] = { SOCK_STREAM, SOCK_DGRAM, SOCK_RAW };
	static const int kFlags[] = { 0, AI_ADDRCONFIG,
		AI_ADDRCONFIG | AI_NUMERICHOST };

	int checks = 0;
	for (size_t i = 0; i < sizeof(kAddresses) / sizeof(kAddresses[0]); i++) {
		for (size_t j = 0; j < sizeof(kSocketTypes) / sizeof(kSocketTypes[0]);
				j++) {
			for (size_t k = 0; k < sizeof(kFlags) / sizeof(kFlags[0]); k++) {
				check(kAddresses[i].address, kAddresses[i].family,
					kSocketTypes[j], kFlags[k]);
				checks++;
			}
		}
	}

	// not an address: no lookup with AI_NUMERICHOST, with or without
	// AI_ADDRCONFIG
	struct addrinfo hints;
	struct addrinfo* result = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_ADDRCONFIG | AI_NUMERICHOST;
	int error = getaddrinfo("no-address.invalid", NULL, &hints, &result);
	checks++;
	if (error != EAI_NONAME) {
		printf("FAIL: a name with AI_NUMERICHOST: %d (%s), expected "
			"EAI_NONAME\n", error, error != 0 ? gai_strerror(error) : "ok");
		sFailures++;
	}
	if (result != NULL)
		freeaddrinfo(result);

	if (sFailures != 0) {
		printf("FAILED: %d of %d checks\n", sFailures, checks);
		return 1;
	}
	printf("PASS: %d checks\n", checks);
	return 0;
}

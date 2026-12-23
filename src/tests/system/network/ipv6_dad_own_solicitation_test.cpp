/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	net_server's duplicate address detection sends a neighbor solicitation
	for the tentative address and listens on the same socket. When the stack
	loops multicast back to the sender, the first thing it hears is its own
	solicitation, with the checksum the stack put in. That copy is not a
	duplicate; a second solicitation and an advertisement for the address
	are.
*/


#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>

#include "IPv6DadPacket.h"


static int sFailures;


static void
check(ipv6_dad_event event, ipv6_dad_event expected, const char* what)
{
	bool ok = event == expected;
	printf("%s %s (event %d, expected %d)\n", ok ? "ok  " : "FAIL", what,
		(int)event, (int)expected);
	if (!ok)
		sFailures++;
}


int
main()
{
	in6_addr tentative;
	in6_addr other;
	inet_pton(AF_INET6, "fec0::5054:ff:fe12:3456", &tentative);
	inet_pton(AF_INET6, "fec0::5054:ff:fe12:9999", &other);

	uint8_t own[sizeof(struct nd_neighbor_solicit)];
	ssize_t length = ipv6_dad_build_ns(own, sizeof(own), tentative);

	uint8_t packet[64];
	memcpy(packet, own, length);
	check(ipv6_dad_event_for(packet, length, tentative, own, length, false),
		IPV6_DAD_OWN_NS, "own solicitation as it was built");

	// as it comes back: the stack has computed the ICMPv6 checksum
	packet[2] = 0x8a;
	packet[3] = 0x1c;
	check(ipv6_dad_event_for(packet, length, tentative, own, length, false),
		IPV6_DAD_OWN_NS, "own solicitation looped back, with its checksum");
	check(ipv6_dad_event_for(packet, length, tentative, own, length, true),
		IPV6_DAD_DUP_NS, "the same solicitation a second time");

	// a solicitation for the address with an option is someone else's
	memcpy(packet, own, length);
	packet[length] = ND_OPT_SOURCE_LINKADDR;
	packet[length + 1] = 1;
	memset(packet + length + 2, 0x52, 6);
	check(ipv6_dad_event_for(packet, length + 8, tentative, own, length, true),
		IPV6_DAD_DUP_NS, "another solicitation for the address");

	memcpy(packet, own, length);
	memcpy(packet + 8, &other, sizeof(other));
	check(ipv6_dad_event_for(packet, length, tentative, own, length, false),
		IPV6_DAD_IGNORE, "solicitation for another address");

	struct nd_neighbor_advert advert;
	memset(&advert, 0, sizeof(advert));
	advert.nd_na_type = ND_NEIGHBOR_ADVERT;
	advert.nd_na_target = tentative;
	check(ipv6_dad_event_for((const uint8_t*)&advert, sizeof(advert),
			tentative, own, length, false),
		IPV6_DAD_DUP_NA, "advertisement for the address");

	printf("%s: %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures == 0 ? 0 : 1;
}

/*
 * SPDX-License-Identifier: MIT
 *
 * Run as root in a writable directory. Model the order in which SLAAC
 * installs an on-link route and then an address. Use a private resolver
 * configuration so the test neither needs nor changes the system DNS.
 */


#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>


#define SERVER "fec0:160:53:1::3"
#define CONFIG "boot/system/settings/network/resolv.conf"


static struct sockaddr_in6
address(const char* text)
{
	struct sockaddr_in6 result = {0};
	result.sin6_len = sizeof(result);
	result.sin6_family = AF_INET6;
	inet_pton(AF_INET6, text, &result.sin6_addr);
	return result;
}


static int
prefix_route(int fd, int operation, const char* mask)
{
	struct ifreq request = {0};
	struct sockaddr_in6 prefix = address("fec0:160:53:1::");
	struct sockaddr_in6 netmask = address(mask);
	strlcpy(request.ifr_name, "loop", IF_NAMESIZE);
	request.ifr_route.destination = (struct sockaddr*)&prefix;
	request.ifr_route.mask = (struct sockaddr*)&netmask;
	request.ifr_route.flags = RTF_STATIC;
	return ioctl(fd, operation, &request, sizeof(request));
}


static int
check_source(void)
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 peer = address("fec0:160:53:1::4");
	peer.sin6_port = htons(53);
	struct sockaddr_in6 source;
	socklen_t size = sizeof(source);
	int result = connect(fd, (struct sockaddr*)&peer, sizeof(peer));
	if (result == 0)
		result = getsockname(fd, (struct sockaddr*)&source, &size);
	close(fd);
	if (result != 0) {
		perror("select source");
		return 1;
	}

	char text[INET6_ADDRSTRLEN];
	inet_ntop(AF_INET6, &source.sin6_addr, text, sizeof(text));
	printf("source for on-link peer: %s (expected " SERVER ")\n", text);
	struct sockaddr_in6 expected = address(SERVER);
	return !IN6_ARE_ADDR_EQUAL(&source.sin6_addr, &expected.sin6_addr);
}


static int
resolve(void)
{
	if (chroot(".") != 0 || chdir("/") != 0) {
		perror("chroot");
		return 1;
	}

	struct addrinfo hints = {0};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo* result;
	int error = getaddrinfo("codex6.test.", NULL, &hints, &result);
	if (error != 0) {
		fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(error));
		return 1;
	}
	struct sockaddr_in* in = (struct sockaddr_in*)result->ai_addr;
	int failed = in->sin_addr.s_addr != inet_addr("192.0.2.160");
	freeaddrinfo(result);

	struct sockaddr_in6 peer = address("fec0::3");
	struct hostent* host = gethostbyaddr(&peer.sin6_addr, sizeof(peer.sin6_addr),
		AF_INET6);
	if (host == NULL || strcmp(host->h_name, "codex6.test") != 0) {
		fprintf(stderr, "reverse lookup of fec0::3 failed\n");
		return 1;
	}
	return failed;
}


static int
answer(int fd, int reverse)
{
	static const unsigned char forwardQuestion[] = "\006codex6\004test\0\0\1\0\1";
	// 32 reversed nibbles of fec0::3 followed by ip6.arpa.
	static const unsigned char reverseQuestion[] =
		"\0013\0010\0010\0010\0010\0010\0010\0010"
		"\0010\0010\0010\0010\0010\0010\0010\0010"
		"\0010\0010\0010\0010\0010\0010\0010\0010"
		"\0010\0010\0010\0010\0010\001c\001e\001f"
		"\003ip6\004arpa\0\0\014\0\1";
	static const unsigned char forwardAnswer[] = {
		0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 192, 0, 2, 160
	};
	static const unsigned char reverseAnswer[] =
		"\xc0\014\0\014\0\1\0\0\0\0\0\015\006codex6\004test\0";
	const unsigned char* question = reverse ? reverseQuestion : forwardQuestion;
	size_t questionSize = reverse
		? sizeof(reverseQuestion) - 1 : sizeof(forwardQuestion) - 1;
	const unsigned char* record = reverse ? reverseAnswer : forwardAnswer;
	size_t recordSize = reverse
		? sizeof(reverseAnswer) - 1 : sizeof(forwardAnswer);

	struct pollfd event = {fd, POLLIN, 0};
	if (poll(&event, 1, 5000) != 1)
		return 1;

	unsigned char packet[512];
	struct sockaddr_in6 peer;
	socklen_t size = sizeof(peer);
	ssize_t count = recvfrom(fd, packet, sizeof(packet), 0,
		(struct sockaddr*)&peer, &size);
	size_t end = 12 + questionSize;
	if (count < (ssize_t)end || memcmp(packet + 12, question, questionSize) != 0)
		return 1;

	// Preserve the transaction ID and question, return one answer.
	memcpy(packet + 2, "\x85\x80\0\1\0\1\0\0\0\0", 10);
	memcpy(packet + end, record, recordSize);
	ssize_t length = end + recordSize;
	return sendto(fd, packet, length, 0, (struct sockaddr*)&peer, size)
		!= length;
}


static int
check_dns(int fd)
{
	struct sockaddr_in6 server = address(SERVER);
	server.sin6_port = htons(53);
	if (bind(fd, (struct sockaddr*)&server, sizeof(server)) != 0) {
		perror("bind DNS server");
		return 1;
	}

	if (mkdir("boot", 0700) != 0 || mkdir("boot/system", 0700) != 0
		|| mkdir("boot/system/settings", 0700) != 0
		|| mkdir("boot/system/settings/network", 0700) != 0)
		return 1;
	FILE* file = fopen(CONFIG, "w");
	if (file == NULL)
		return 1;
	fputs("nameserver " SERVER "\noptions attempts:1 timeout:2\n", file);
	if (fclose(file) != 0)
		return 1;

	fflush(stdout);
	pid_t child = fork();
	if (child < 0)
		return 1;
	if (child == 0) {
		close(fd);
		alarm(10);
		_exit(resolve());
	}

	int failed = answer(fd, 0) || answer(fd, 1);
	int status;
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status)
		|| WEXITSTATUS(status) != 0)
		failed = 1;
	printf("A and PTR via " SERVER " only: %s\n", failed ? "FAIL" : "PASS");
	return failed;
}


int
main(void)
{
	char directory[] = "ipv6_dns_XXXXXX";
	if (mkdtemp(directory) == NULL || chdir(directory) != 0) {
		perror("create test directory");
		return 1;
	}

	int failed = 1;
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	const char* masks[] = {"ffff:ffff:ffff::", "ffff:ffff:ffff:ffff::"};
	int routes = 0;
	for (; routes < 2; routes++) {
		if (prefix_route(fd, SIOCADDRT, masks[routes]) != 0) {
			perror("add prefix route");
			goto cleanup;
		}
	}

	struct ifaliasreq alias = {0};
	strlcpy(alias.ifra_name, "loop", IF_NAMESIZE);
	struct sockaddr_in6 server = address(SERVER);
	struct sockaddr_in6 mask = address(masks[1]);
	memcpy(&alias.ifra_addr, &server, sizeof(server));
	memcpy(&alias.ifra_mask, &mask, sizeof(mask));
	if (ioctl(fd, SIOCAIFADDR, &alias, sizeof(alias)) != 0) {
		perror("add address");
		goto cleanup;
	}

	failed = check_source();
	failed |= check_dns(fd);

	struct ifreq remove = {0};
	strlcpy(remove.ifr_name, "loop", IF_NAMESIZE);
	memcpy(&remove.ifr_addr, &server, sizeof(server));
	if (ioctl(fd, SIOCDIFADDR, &remove, sizeof(remove)) != 0) {
		perror("remove address");
		failed = 1;
	}

cleanup:
	while (routes > 0) {
		if (prefix_route(fd, SIOCDELRT, masks[--routes]) != 0) {
			perror("remove prefix route");
			failed = 1;
		}
	}
	close(fd);
	unlink(CONFIG);
	rmdir("boot/system/settings/network");
	rmdir("boot/system/settings");
	rmdir("boot/system");
	rmdir("boot");
	if (chdir("..") != 0 || rmdir(directory) != 0)
		failed = 1;
	return failed;
}

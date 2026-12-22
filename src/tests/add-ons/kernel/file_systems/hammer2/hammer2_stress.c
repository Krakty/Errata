// SPDX-License-Identifier: MIT
// Run inside a new test directory on a scratch volume. The crash mode writes
// until interrupted. After a power cut, run "verify" in the same directory.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


#define REQUIRE(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #expr, strerror(errno)); \
	exit(1); } } while (0)


static void
write_record(const char* name, uint32_t value, size_t blocks)
{
	uint32_t buffer[16384];
	size_t i;
	int fd;
	for (i = 0; i < 16384; i++)
		buffer[i] = value ^ ((uint32_t)i * 2654435761U);
	fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(fd >= 0);
	for (i = 0; i < blocks; i++)
		REQUIRE(write(fd, buffer, sizeof(buffer)) == sizeof(buffer));
	REQUIRE(fsync(fd) == 0);
	REQUIRE(close(fd) == 0);
}


static void
verify_record(const char* name, uint32_t value, size_t blocks)
{
	int fd = open(name, O_RDONLY);
	uint32_t buffer[16384];
	size_t block, i;
	REQUIRE(fd >= 0);
	for (block = 0; block < blocks; block++) {
		REQUIRE(read(fd, buffer, sizeof(buffer)) == sizeof(buffer));
		for (i = 0; i < 16384; i++)
			REQUIRE(buffer[i] == (value ^ ((uint32_t)i * 2654435761U)));
	}
	REQUIRE(read(fd, buffer, 1) == 0);
	REQUIRE(close(fd) == 0);
}


int
main(int argc, char** argv)
{
	uint32_t values[64] = {0};
	uint32_t i;
	int index;
	if (argc != 2)
		return 2;
	if (!strcmp(argv[1], "crash") || !strcmp(argv[1], "crash-sync")) {
		write_record("stable", 159, 32);
		puts("stable fsynced");
		fflush(stdout);
		for (i = 1; ; i++) {
			write_record("staging", i, 16);
			REQUIRE(rename("staging", "latest") == 0);
			if (!strcmp(argv[1], "crash-sync")) {
				// Publish the rename along with a small fsync. An external
				// observer records the last acknowledged generation.
				uint32_t words[1024];
				size_t j;
				int fd = open("counter", O_CREAT | O_RDWR, 0644);
				REQUIRE(fd >= 0);
				for (j = 0; j < 1024; j++)
					words[j] = i;
				REQUIRE(write(fd, words, sizeof(words)) == sizeof(words));
				REQUIRE(fsync(fd) == 0);
				REQUIRE(close(fd) == 0);
				printf("acknowledged %u\n", i);
			}
			printf("writing generation %u\n", i + 1);
			fflush(stdout);
		}
	}
	if (strcmp(argv[1], "verify") == 0) {
		uint32_t generation = 0;
		int fd;
		verify_record("stable", 159, 32);
		fd = open("latest", O_RDONLY);
		REQUIRE(fd >= 0 && read(fd, &generation, 4) == 4);
		REQUIRE(close(fd) == 0);
		verify_record("latest", generation, 16);
		if (access("counter", F_OK) == 0) {
			uint32_t words[1024];
			size_t j;
			fd = open("counter", O_RDONLY);
			REQUIRE(fd >= 0 && read(fd, words, sizeof(words)) == sizeof(words));
			REQUIRE(close(fd) == 0);
			for (j = 1; j < 1024; j++)
				REQUIRE(words[j] == words[0]);
			REQUIRE(words[0] <= generation);
			printf("counter %u verified\n", words[0]);
		}
		printf("stable and published generation %u verified\n", generation);
		return 0;
	}
	if (strcmp(argv[1], "namespace") != 0)
		return 2;

	srand(159);
	for (i = 1; i <= 2000; i++) {
		int a = rand() % 64;
		int b = rand() % 64;
		char from[64], to[64];
		snprintf(from, sizeof(from), "item-%d", a);
		snprintf(to, sizeof(to), "item-%d", b);
		if (!values[a]) {
			write_record(from, i, 1);
			values[a] = i;
		} else {
			switch (rand() % 4) {
				case 0:
					REQUIRE(unlink(from) == 0);
					values[a] = 0;
					break;
				case 1:
					REQUIRE(rename(from, to) == 0);
					if (values[a] != values[b]) {
						values[b] = values[a];
						values[a] = 0;
					}
					break;
				case 2:
					if (!values[b]) {
						REQUIRE(link(from, to) == 0);
						values[b] = values[a];
					}
					break;
				case 3:
					verify_record(from, values[a], 1);
					break;
			}
		}
	}
	for (index = 0; index < 64; index++) {
		char name[64];
		snprintf(name, sizeof(name), "item-%d", index);
		if (values[index])
			verify_record(name, values[index], 1);
		else
			REQUIRE(access(name, F_OK) != 0 && errno == ENOENT);
	}
	puts("2000 namespace operations verified");
	return 0;
}

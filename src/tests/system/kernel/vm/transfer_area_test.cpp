/*
 * Copyright 2005-2009, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include <OS.h>
#include <syscalls.h>

#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


static const char *kPortName = "transfer area test";


/*!	Creates an area, writes \a text to it and transfers it to the team that
	owns the test port, then sends that team the ID of the area.
*/
static int
send_area(const char *text)
{
	port_id port = find_port(kPortName);
	if (port < B_OK) {
		fprintf(stderr, "Area receiver is not yet running.\n");
		return -1;
	}
	port_info info;
	get_port_info(port, &info);

	char *address;
	area_id area = create_area("test transfer area", (void **)&address,
		B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area < 0) {
		fprintf(stderr, "Could not create area: %s.\n", strerror(area));
		return 1;
	}

	sprintf(address, "Oh my god - it's working! (%s)", text);
	area_id targetArea = _kern_transfer_area(area, (void **)&address,
		B_ANY_ADDRESS, info.team);
	if (targetArea < 0) {
		fprintf(stderr, "Could not transfer area: %s.\n",
			strerror(targetArea));
		return 1;
	}

	write_port(port, targetArea, NULL, 0);
	return 0;
}


/*!	Usage: transfer_area_test [text]
	Without an argument, the test receives an area from a child it forks,
	which sends it like "transfer_area_test child" would, and checks it.
	With one, it sends an area to a receiver that is already running.
*/
int
main(int argc, char **argv)
{
	if (argc > 1)
		return send_area(argv[1]);

	port_id port = create_port(1, kPortName);
	if (port < 0) {
		fprintf(stderr, "Could not create port: %s.\n", strerror(port));
		return 1;
	}

	pid_t child = fork();
	if (child < 0) {
		perror("fork");
		return 1;
	}
	if (child == 0)
		_exit(send_area("child"));

	area_id area;
	ssize_t size = read_port_etc(port, (int32 *)&area, NULL, 0,
		B_RELATIVE_TIMEOUT, 10000000);
	int status;
	waitpid(child, &status, 0);
	if (size < B_OK) {
		fprintf(stderr, "FAIL: reading from the port failed: %s.\n",
			strerror(size));
		return 1;
	}

	printf("Received Area %" B_PRId32 "\n", area);
	area_info info;
	if (get_area_info(area, &info) != B_OK) {
		fprintf(stderr, "FAIL: could not get area info.\n");
		return 1;
	}
	printf("  name = \"%s\", base = %p, size = %#lx, team = %" B_PRId32 "\n",
		info.name, info.address, info.size, info.team);
	printf("  contents: %s\n", (char *)info.address);

	const char *expected = "Oh my god - it's working! (child)";
	bool ok = info.team == getpid()
		&& strcmp((char *)info.address, expected) == 0;
	delete_area(area);

	printf("%s\n", ok ? "PASS" : "FAIL: wrong team or contents");
	return ok ? 0 : 1;
}

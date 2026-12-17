// SPDX-License-Identifier: MIT
#include "Volume.h"

#include <inttypes.h>
#include <stdio.h>


int
main(int argc, char** argv)
{
	if (argc > 2) {
		fprintf(stderr, "usage: %s [mount-point]\n", argv[0]);
		return 2;
	}
	int fd = open(argc == 2 ? argv[1] : ".", O_RDONLY);
	if (fd < 0) {
		perror("open");
		return 1;
	}
	Hammer2::Counters s;
	int result = ioctl(fd, 'H2st', &s, sizeof(s));
	if (result < 0)
		perror("H2st");
	close(fd);
	if (result < 0)
		return 1;

	printf("commits=%" PRIu64 " writes=%" PRIu64 " write_us=%" PRIu64
		" map_us=%" PRIu64 " barrier_us=%" PRIu64 " header_us=%" PRIu64
		" index_us=%" PRIu64 " hits=%" PRIu64 " miss=%" PRIu64
		" cache=%" PRIu64 " nodes=%" PRIu64 " requests=%" PRIu64 "\n",
		s.commits, s.writes, s.writeTime, s.mapTime, s.barrierTime, s.headerTime,
		s.indexTime, s.pageHits, s.pageMisses, s.cacheBytes, s.nodes, s.requests);
	return 0;
}

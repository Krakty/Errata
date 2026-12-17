#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static const int kAreaPagesCount = 4 * 1024;	// 16 MB


/*!	Reproduces bug #2471: a page fault in the parent while the child of a
	fork() deletes its copy of the area, which merges the area's caches.
	Usage: page_fault_cache_merge_test [rounds]
	Runs 1000 rounds by default; 0 runs until killed, as the test used to.
*/
int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 1000;
	for (int round = 0; rounds == 0 || round < rounds; round++) {
		uint8* address;
		area_id area = create_area("test area", (void**)&address, B_ANY_ADDRESS,
			kAreaPagesCount * B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			fprintf(stderr, "Creating the area failed: %s", strerror(area));
			exit(1);
		}

		// touch half of the pages
		for (int i = 0; i < kAreaPagesCount / 2; i++)
			address[i * B_PAGE_SIZE] = 42;

		// fork
		pid_t child = fork();
		if (child < 0) {
			perror("fork() failed");
			exit(1);
		}

		if (child == 0) {
			// child

			// delete the copied area
			delete_area(area_for(address));

			exit(0);
		}

		// parent

		// touch the other half of the pages
		for (int i = kAreaPagesCount / 2; i < kAreaPagesCount; i++)
			address[i * B_PAGE_SIZE] = 42;

		int status;
		while (wait(&status) != child);

		delete_area(area);
	}

	printf("PASS: %d rounds\n", rounds);
	return 0;
}

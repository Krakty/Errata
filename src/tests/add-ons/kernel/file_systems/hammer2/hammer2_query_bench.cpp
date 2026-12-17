// SPDX-License-Identifier: MIT
// Use a fresh scratch volume. Run identically on BFS and HAMMER2.
#include <assert.h>
#include <fcntl.h>
#include <fs_attr.h>
#include <fs_index.h>
#include <fs_query.h>
#include <stdio.h>
#include <sys/stat.h>
#include <TypeConstants.h>
#include <unistd.h>


static void
Measure(dev_t device, const char* key)
{
	for (int run = 0; run < 4; run++) {
		bigtime_t start = system_time();
		for (int i = 0; i < 200; i++) {
			char expression[64];
			snprintf(expression, sizeof(expression), "%s%04d", key, i * 31 % 1000);
			DIR* query = fs_open_query(device, expression, 0);
			assert(query != NULL);
			assert(fs_read_query(query) != NULL);
			assert(fs_read_query(query) == NULL);
			assert(fs_close_query(query) == 0);
		}
		if (run)
			printf("%s run %d %.2f us/query\n", key, run,
				(system_time() - start) / 200.0);
	}
}


int
main()
{
	struct stat st;
	assert(stat(".", &st) == 0);
	assert(fs_create_index(st.st_dev, "bench:key", B_STRING_TYPE, 0) == 0);
	for (int i = 0; i < 1000; i++) {
		char name[64];
		snprintf(name, sizeof(name), "item%04d", i);
		int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0644);
		assert(fd >= 0);
		assert(fs_write_attr(fd, "bench:key", B_STRING_TYPE, 0, name, 9) == 9);
		assert(close(fd) == 0);
	}
	sync();
	Measure(st.st_dev, "name=item");
	Measure(st.st_dev, "bench:key=item");
	return 0;
}

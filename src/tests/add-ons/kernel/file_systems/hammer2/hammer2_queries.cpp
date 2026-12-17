// SPDX-License-Identifier: MIT
// Run on a scratch volume before and after remount.
#include <assert.h>
#include <fcntl.h>
#include <fs_attr.h>
#include <fs_index.h>
#include <fs_query.h>
#include <Message.h>
#include <NodeMonitor.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static void
Expect(port_id port, int32 expected)
{
	char buffer[4096];
	int32 code;
	ssize_t bytes = read_port_etc(port, &code, buffer, sizeof(buffer),
		B_RELATIVE_TIMEOUT, 2000000);
	assert(bytes > 0);
	BMessage message;
	assert(message.Unflatten(buffer) == B_OK);
	int32 opcode;
	assert(message.what == B_QUERY_UPDATE);
	assert(message.FindInt32("opcode", &opcode) == B_OK && opcode == expected);
	printf("query notification %" B_PRId32 "\n", opcode);
}


static void
Check(dev_t device, const char* predicate, unsigned expected)
{
	DIR* query = fs_open_query(device, predicate, 0);
	assert(query);
	unsigned count = 0;
	while (fs_read_query(query))
		count++;
	assert(fs_close_query(query) == 0);
	printf("%s returned %u\n", predicate, count);
	assert(count == expected);
}


int
main(int argc, char** argv)
{
	assert(argc == 2);
	struct stat st;
	assert(stat(".", &st) == 0);
	dev_t device = st.st_dev;
	if (!strcmp(argv[1], "write")) {
		// Installer already creates this index on a boot volume.
		const char* tracker = "_trk/qrylastchange";
		index_info info;
		if (fs_stat_index(device, tracker, &info) != 0)
			assert(fs_create_index(device, tracker, B_INT32_TYPE, 0) == 0);
		assert(fs_stat_index(device, tracker, &info) == 0 && info.type == B_INT32_TYPE);
		assert(fs_create_index(device, "H2:score", B_INT32_TYPE, 0) == 0);
		port_id port = create_port(16, "hammer2 live query");
		assert(port >= 0);
		DIR* query = fs_open_live_query(device, "H2:score>=159", 0, port, 159);
		assert(query && !fs_read_query(query));
		int fd = open("h2-result", O_CREAT | O_EXCL | O_RDWR, 0644);
		assert(fd >= 0);
		int32 score = 159;
		assert(fs_write_attr(fd, "H2:score", B_INT32_TYPE, 0, &score, 4) == 4);
		Expect(port, B_ENTRY_CREATED);
		assert(link("h2-result", "h2-other") == 0);
		Expect(port, B_ENTRY_CREATED);
		assert(rename("h2-other", "h2-renamed") == 0);
		Expect(port, B_ENTRY_REMOVED);
		Expect(port, B_ENTRY_CREATED);
		assert(fs_remove_attr(fd, "H2:score") == 0);
		Expect(port, B_ENTRY_REMOVED);
		Expect(port, B_ENTRY_REMOVED);
		assert(fs_write_attr(fd, "H2:score", B_INT32_TYPE, 0, &score, 4) == 4);
		Expect(port, B_ENTRY_CREATED);
		Expect(port, B_ENTRY_CREATED);
		assert(write(fd, "hello", 5) == 5);
		assert(fsync(fd) == 0);
		assert(close(fd) == 0);
		assert(fs_close_query(query) == 0 && delete_port(port) == B_OK);
	} else
		assert(!strcmp(argv[1], "read"));
	Check(device, "H2:score=159", 2);
	Check(device, "H2:score>159", 0);
	Check(device, "(H2:score>=158)&&(name=h2-r*)", 2);
	Check(device, "(name=h2-result)&&(size=5)", 1);
	Check(device, "(size=5)&&(name=h2-result)", 1);
	Check(device, "(name=h2-result)&&(size<1)", 0);
	Check(device, "(name=h2-result)&&(last_modified>1)", 1);
	Check(device, "(last_modified>1)&&(name=h2-renamed)", 1);
	puts("PASS");
	return 0;
}

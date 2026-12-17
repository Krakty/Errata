/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Haiku ticket #20261: a file saved by StyledEdit kept its place in a
	Tracker window sorted by modification time.

	StyledEdit writes the text and then sets the file size (BFile::SetSize(),
	like ftruncate()). The size change also sets the modification time, but
	bfs_write_stat() reported only B_STAT_SIZE, and the close of the file
	reported nothing, as the last_modified index was already up to date. A
	node monitor never saw B_STAT_MODIFICATION_TIME, so Tracker did not sort
	the file again.

	This test watches a file in the given folder (default: the current one)
	and checks that each way of changing its contents reports
	B_STAT_MODIFICATION_TIME along with the new time.

	Usage: bfs_stat_notify_test [folder]
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Autolock.h>
#include <Looper.h>
#include <NodeMonitor.h>
#include <OS.h>


class StatWatcher : public BLooper {
public:
	StatWatcher()
		:
		BLooper("stat watcher"),
		fFields(0),
		fCount(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != B_NODE_MONITOR) {
			BLooper::MessageReceived(message);
			return;
		}
		if (message->GetInt32("opcode", 0) == B_STAT_CHANGED) {
			fFields |= message->GetInt32("fields", 0);
			fCount++;
		}
	}

	void Reset()
	{
		BAutolock _(this);
		fFields = 0;
		fCount = 0;
	}

	void Get(int32& fields, int32& count)
	{
		BAutolock _(this);
		fields = fFields;
		count = fCount;
	}

private:
	int32	fFields;
	int32	fCount;
};


static int sFailures = 0;


static void
make_old(const char* path)
{
	struct timespec times[2] = {{1000000000, 0}, {1000000000, 0}};
	if (utimensat(AT_FDCWD, path, times, 0) != 0)
		fprintf(stderr, "utimensat(): %s\n", strerror(errno));
}


static void
check(StatWatcher* watcher, const char* path, const char* what)
{
	// let the node monitor messages arrive
	snooze(500000);

	int32 fields;
	int32 count;
	watcher->Get(fields, count);

	struct stat st;
	stat(path, &st);
	bool timeChanged = st.st_mtim.tv_sec != 1000000000;
	bool reported = (fields & B_STAT_MODIFICATION_TIME) != 0;

	printf("%s %s: %" B_PRId32 " B_STAT_CHANGED, fields 0x%" B_PRIx32
		", modification time %s, B_STAT_MODIFICATION_TIME %s\n",
		timeChanged && reported ? "PASS" : "FAIL", what, count, fields,
		timeChanged ? "changed" : "unchanged",
		reported ? "reported" : "NOT reported");
	if (!timeChanged || !reported)
		sFailures++;
}


int
main(int argc, char** argv)
{
	const char* folder = argc > 1 ? argv[1] : ".";
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/bfs_stat_notify_test.file", folder);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, "x\n", 2) != 2) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 2;
	}
	close(fd);

	struct stat st;
	stat(path, &st);
	node_ref node;
	node.device = st.st_dev;
	node.node = st.st_ino;

	StatWatcher* watcher = new StatWatcher;
	watcher->Run();
	status_t status = watch_node(&node, B_WATCH_STAT, watcher);
	if (status != B_OK) {
		fprintf(stderr, "watch_node(): %s\n", strerror(status));
		return 2;
	}

	// ftruncate() alone
	make_old(path);
	snooze(200000);
	watcher->Reset();
	fd = open(path, O_RDWR);
	ftruncate(fd, 7);
	close(fd);
	check(watcher, path, "ftruncate()");

	// write, then set the size (what StyledEdit's save does)
	make_old(path);
	snooze(200000);
	watcher->Reset();
	fd = open(path, O_RDWR);
	write(fd, "x\nabc", 5);
	ftruncate(fd, 5);
	close(fd);
	check(watcher, path, "write() + ftruncate()");

	// write only
	make_old(path);
	snooze(200000);
	watcher->Reset();
	fd = open(path, O_RDWR);
	write(fd, "hello world\n", 12);
	close(fd);
	check(watcher, path, "write()");

	stop_watching(watcher);
	watcher->Lock();
	watcher->Quit();
	unlink(path);

	if (sFailures != 0) {
		printf("FAIL: %d case(s) did not report the new modification time\n",
			sFailures);
		return 1;
	}
	printf("PASS: all cases reported the new modification time\n");
	return 0;
}

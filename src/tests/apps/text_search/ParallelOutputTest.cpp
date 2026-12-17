/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #16360: TextSearch sometimes listed results without a file name,
 * which could not be opened. TextSearch runs several grep processes at once
 * (xargs -P) on one output pipe. grep buffers its output in blocks, so the
 * lines of two processes could be cut and mixed, and the Grepper parsed a
 * file name out of the middle of a line.
 *
 * The test greps many files with many matching lines through TextSearch's
 * own Grepper and checks that every reported file is one of them and that
 * every line arrives with its file.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <set>
#include <string>

#include <Application.h>
#include <Handler.h>
#include <Looper.h>
#include <Message.h>
#include <OS.h>
#include <String.h>

#include "ChangesIterator.h"
#include "Grepper.h"
#include "Model.h"


static const int kFileCount = 6000;
static const int kLineCount = 20;


class Collector : public BHandler {
public:
	Collector()
		:
		BHandler("collector"),
		fDone(create_sem(0, "grep done")),
		fLines(0),
		fBadLines(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case MSG_REPORT_RESULT:
			{
				const char* name;
				if (message->FindString("filename", &name) != B_OK)
					break;
				const char* leaf = strrchr(name, '/');
				leaf = leaf != NULL ? leaf + 1 : name;
				const char* text;
				for (int32 i = 0;
						message->FindString("text", i, &text) == B_OK; i++) {
					fLines++;
					// each line names its own file
					if (strstr(text, leaf) == NULL)
						fBadLines++;
				}
				fNames.insert(name);
				break;
			}
			case MSG_SEARCH_FINISHED:
				release_sem(fDone);
				break;
			default:
				BHandler::MessageReceived(message);
		}
	}

	sem_id						fDone;
	std::set<std::string>		fNames;
	int							fLines;
	int							fBadLines;
};


int
main()
{
	BApplication app("application/x-vnd.Haiku-ParallelOutputTest");

	char dir[] = "/tmp/text_search_parallel_XXXXXX";
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 2;
	}

	Model model;
	ChangesIterator* iterator = new ChangesIterator(&model);
	std::set<std::string> files;
	for (int i = 0; i < kFileCount; i++) {
		BString path;
		path.SetToFormat("%s/file%03d.txt", dir, i);
		FILE* file = fopen(path.String(), "w");
		for (int line = 0; line < kLineCount; line++) {
			fprintf(file, "size_t value%d; // file%03d.txt, some text to make"
				" the line a bit longer\n", line, i);
		}
		fclose(file);
		files.insert(path.String());
		iterator->EntryAdded(path.String());
	}

	BLooper* looper = new BLooper("results");
	Collector* collector = new Collector;
	looper->AddHandler(collector);
	looper->Run();

	Grepper* grepper = new Grepper("size_t", "", &model, collector, iterator);
	grepper->Start();
	if (acquire_sem_etc(collector->fDone, 1, B_RELATIVE_TIMEOUT, 120000000)
			!= B_OK) {
		printf("FAIL: the search did not finish\n");
		return 2;
	}
	delete grepper;

	looper->Lock();
	int unknown = 0;
	std::set<std::string>::iterator it = collector->fNames.begin();
	for (; it != collector->fNames.end(); it++) {
		if (files.find(*it) == files.end()) {
			if (unknown++ < 5)
				printf("unknown file name: \"%.60s\"\n", it->c_str());
		}
	}
	int failures = 0;
	printf("%d of %d lines reported, %d with the wrong file, %d unknown file"
		" names, %d of %d files\n", collector->fLines,
		kFileCount * kLineCount, collector->fBadLines, unknown,
		(int)collector->fNames.size() - unknown, kFileCount);
	if (collector->fLines != kFileCount * kLineCount
		|| collector->fBadLines != 0 || unknown != 0
		|| (int)collector->fNames.size() != kFileCount) {
		failures++;
	}
	looper->Quit();

	for (it = files.begin(); it != files.end(); it++)
		unlink(it->c_str());
	rmdir(dir);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

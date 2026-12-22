/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Ticket #20535: when a file that matched was changed so that it no longer
 * matches, TextSearch's live update kept it in the results. The update greps
 * the changed files and reports a file without text to have it removed, but
 * only did so for files that no longer existed.
 *
 * The test greps a folder's changed files with TextSearch's own Grepper and
 * ChangesIterator, as the window does on node monitor events, and checks what
 * is reported for each file. (Removed files are taken out of the results by
 * the window itself.)
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <map>
#include <string>

#include <Application.h>
#include <Entry.h>
#include <Handler.h>
#include <Looper.h>
#include <Message.h>
#include <OS.h>
#include <String.h>

#include "ChangesIterator.h"
#include "Grepper.h"
#include "Model.h"


static int sFailures = 0;


class Collector : public BHandler {
public:
	Collector()
		:
		BHandler("collector"),
		fDone(create_sem(0, "grep done"))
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
				type_code type;
				int32 count = 0;
				message->GetInfo("text", &type, &count);
				fResults[name] = count;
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
	std::map<std::string, int32> fResults;
};


static void
write_file(const BString& path, const char* contents)
{
	FILE* file = fopen(path.String(), "w");
	fputs(contents, file);
	fclose(file);
}


static void
check(Collector* collector, const BString& path, int32 expected,
	const char* what)
{
	std::map<std::string, int32>::iterator it
		= collector->fResults.find(path.String());
	int32 count = it == collector->fResults.end() ? -1 : it->second;
	bool ok = count == expected;
	printf("%s: %s, reported %s (%" B_PRId32 " lines)\n", ok ? "ok" : "FAIL",
		what, count < 0 ? "nothing" : count == 0 ? "no match" : "a match",
		count < 0 ? 0 : count);
	if (!ok)
		sFailures++;
}


int
main()
{
	BApplication app("application/x-vnd.Haiku-UpdateUnmatchedTest");

	char dir[] = "/tmp/text_search_update_XXXXXX";
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 2;
	}
	BString stillMatches = BString(dir) << "/still_matches.txt";
	BString noLongerMatches = BString(dir) << "/no_longer_matches.txt";
	BString added = BString(dir) << "/added.txt";

	// the results of the first search contain these two
	write_file(stillMatches, "size_t a\n");
	write_file(noLongerMatches, "size_t b\n");

	// then they change
	write_file(stillMatches, "size_t a\nsize_t again\n");
	write_file(noLongerMatches, "nothing here\n");
	write_file(added, "size_t d\n");

	Model model;
	model.fState = STATE_UPDATE;
	ChangesIterator* iterator = new ChangesIterator(&model);
	iterator->EntryChanged(stillMatches.String());
	iterator->EntryChanged(noLongerMatches.String());
	iterator->EntryAdded(added.String());

	BLooper* looper = new BLooper("results");
	Collector* collector = new Collector;
	looper->AddHandler(collector);
	looper->Run();

	Grepper* grepper = new Grepper("size_t", "", &model, collector, iterator);
	if (!grepper->IsValid()) {
		printf("FAIL: Grepper not valid\n");
		return 2;
	}
	grepper->Start();
	if (acquire_sem_etc(collector->fDone, 1, B_RELATIVE_TIMEOUT, 30000000)
			!= B_OK) {
		printf("FAIL: the update did not finish\n");
		return 2;
	}
	delete grepper;

	looper->Lock();
	check(collector, stillMatches, 2, "changed file that still matches");
	check(collector, noLongerMatches, 0,
		"changed file that no longer matches");
	check(collector, added, 1, "added file that matches");
	looper->Quit();

	unlink(stillMatches.String());
	unlink(noLongerMatches.String());
	unlink(added.String());
	rmdir(dir);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}

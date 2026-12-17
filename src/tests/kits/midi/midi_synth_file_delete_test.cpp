// SPDX-License-Identifier: MIT
// Ticket #16967: deleting a BMidiSynthFile while it plays crashed in the
// consumer's event thread (fluid_synth_noteon).
#include <Entry.h>
#include <MidiSynthFile.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s file.mid [rounds]\n", argv[0]);
		return 2;
	}
	int rounds = argc > 2 ? atoi(argv[2]) : 50;
	// "nostart": never play; "full": let the file play to its end first
	bool start = argc <= 3 || strcmp(argv[3], "nostart") != 0;
	bool full = argc > 3 && strcmp(argv[3], "full") == 0;
	entry_ref ref;
	if (get_ref_for_path(argv[1], &ref) != B_OK)
		return 2;
	for (int i = 0; i < rounds; i++) {
		BMidiSynthFile* file = new BMidiSynthFile;
		if (file->LoadFile(&ref) != B_OK) {
			printf("LoadFile failed\n");
			return 1;
		}
		if (start)
			file->Start();
		snooze(full ? 6000000 : 20000 + (rand() % 200000));
		delete file;
		printf("round %d ok\n", i);
		fflush(stdout);
	}
	printf("PASS\n");
	return 0;
}

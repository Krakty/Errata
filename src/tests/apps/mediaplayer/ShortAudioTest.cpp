/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #16600: MediaPlayer died with a divide
	error on a WAV file shorter than one video frame (40 ms at 25 fps),
	because Controller::_FrameDuration() was 0.

	Writes 16-bit PCM WAV files of 1 to 100 ms, opens each in MediaPlayer
	and checks that MediaPlayer is still running two seconds later.
*/


#include <Application.h>
#include <Directory.h>
#include <Entry.h>
#include <OS.h>
#include <Roster.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static const char* kSignature = "application/x-vnd.Haiku-MediaPlayer";


static void
put16(FILE* file, uint16 value)
{
	fputc(value & 0xff, file);
	fputc(value >> 8, file);
}


static void
put32(FILE* file, uint32 value)
{
	put16(file, value & 0xffff);
	put16(file, value >> 16);
}


static bool
write_wav(const char* path, int milliseconds, int channels, int rate)
{
	FILE* file = fopen(path, "wb");
	if (file == NULL)
		return false;
	uint32 frames = rate * milliseconds / 1000;
	uint32 dataSize = frames * channels * 2;
	fwrite("RIFF", 1, 4, file);
	put32(file, 36 + dataSize);
	fwrite("WAVEfmt ", 1, 8, file);
	put32(file, 16);
	put16(file, 1);
	put16(file, channels);
	put32(file, rate);
	put32(file, rate * channels * 2);
	put16(file, channels * 2);
	put16(file, 16);
	fwrite("data", 1, 4, file);
	put32(file, dataSize);
	for (uint32 i = 0; i < frames; i++) {
		int16 sample = (int16)(8000 * sin(i / 10.0));
		for (int c = 0; c < channels; c++)
			put16(file, (uint16)sample);
	}
	fclose(file);
	return true;
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.RenkuOS-mediaplayer-short-test");

	const char* directory = argc > 1 ? argv[1] : "/boot/home/short_audio_test";
	create_directory(directory, 0755);

	static const int kLengths[] = { 1, 5, 20, 39, 41, 100 };
	static const int kRates[][2] = { { 2, 44100 }, { 1, 8000 } };

	int failures = 0;
	int runs = 0;
	for (size_t l = 0; l < sizeof(kLengths) / sizeof(kLengths[0]); l++) {
		for (size_t r = 0; r < 2; r++) {
			char path[B_PATH_NAME_LENGTH];
			snprintf(path, sizeof(path), "%s/short_%dms_%dch_%d.wav",
				directory, kLengths[l], kRates[r][0], kRates[r][1]);
			if (!write_wav(path, kLengths[l], kRates[r][0], kRates[r][1])) {
				printf("FAIL: can't write %s\n", path);
				return 1;
			}

			// MediaPlayer is single launch; start from a fresh instance.
			for (team_id running; (running = be_roster->TeamFor(kSignature))
					>= 0;) {
				kill_team(running);
				snooze(200000);
			}

			entry_ref ref;
			get_ref_for_path(path, &ref);
			BMessage refs(B_REFS_RECEIVED);
			refs.AddRef("refs", &ref);
			team_id team;
			status_t status = be_roster->Launch(kSignature, &refs, &team);
			if (status != B_OK) {
				printf("FAIL: can't launch MediaPlayer: %s\n",
					strerror(status));
				return 1;
			}

			snooze(2000000);
			team_info info;
			runs++;
			if (get_team_info(team, &info) != B_OK) {
				printf("FAIL: MediaPlayer died on %s\n", path);
				failures++;
			} else {
				printf("ok: %s\n", path);
				kill_team(team);
			}
			snooze(500000);
		}
	}

	printf("%d files, %d failures: %s\n", runs, failures,
		failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

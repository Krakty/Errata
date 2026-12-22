/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #20566: a BGameSound destroyed, or its
	gain and pan changed, while the producer thread plays it.

	- "destroy": BPushGameSound and BStreamingGameSound (hook) objects are
	  started and deleted while playing. The subclass destructor used to free
	  the buffer (or drop its vtable) before ~BGameSound stopped playback.
	- "ramp": SetGain()/SetPan() with ramps are called in a tight loop while
	  playing; the producer thread used to run UpdateMods() on a ramp another
	  thread had just deleted.

	Run it under the guarded heap so that a use after free faults at once:
	LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=g game_sound_destroy_test
	It needs a running media_server and a system mixer that pulls buffers
	(an audio output device).
*/


#include <Application.h>
#include <MediaDefs.h>
#include <OS.h>
#include <PushGameSound.h>
#include <StreamingGameSound.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static gs_audio_format
make_format()
{
	gs_audio_format format;
	memset(&format, 0, sizeof(format));
	format.frame_rate = 44100;
	format.channel_count = 2;
	format.format = gs_audio_format::B_GS_F;
	format.byte_order = B_MEDIA_LITTLE_ENDIAN;
	format.buffer_size = 0;
	return format;
}


static void
stream_hook(void* cookie, void* buffer, size_t byteCount,
	BStreamingGameSound* sound)
{
	// Touch the object the way a real hook would.
	float* samples = (float*)buffer;
	for (size_t i = 0; i < byteCount / sizeof(float); i++)
		samples[i] = (i & 64) ? 0.05f : -0.05f;
	(void)sound->Format();
	*(int32*)cookie += 1;
}


static int
test_destroy(int rounds)
{
	gs_audio_format format = make_format();
	int32 calls = 0;

	for (int i = 0; i < rounds; i++) {
		BStreamingGameSound* sound;
		if ((i & 1) == 0)
			sound = new BPushGameSound(512, &format, 4);
		else {
			BStreamingGameSound* streaming
				= new BStreamingGameSound(512, &format, 2);
			streaming->SetStreamHook(stream_hook, &calls);
			sound = streaming;
		}

		if (sound->InitCheck() != B_OK) {
			printf("FAIL: InitCheck: %s\n", strerror(sound->InitCheck()));
			delete sound;
			return 1;
		}
		if (sound->StartPlaying() != B_OK) {
			printf("FAIL: StartPlaying\n");
			delete sound;
			return 1;
		}
		snooze(1000 + (rand() % 30) * 1000);
		delete sound;
	}

	printf("destroy: %d rounds, %" B_PRId32 " hook calls\n", rounds, calls);
	if (calls == 0) {
		printf("FAIL: the stream hook never ran; is there an audio output?\n");
		return 1;
	}
	return 0;
}


static int
test_ramp(bigtime_t duration)
{
	gs_audio_format format = make_format();
	int32 calls = 0;
	BStreamingGameSound* sound = new BStreamingGameSound(256, &format, 2);
	sound->SetStreamHook(stream_hook, &calls);
	if (sound->InitCheck() != B_OK || sound->StartPlaying() != B_OK) {
		printf("FAIL: could not start the ramp sound\n");
		delete sound;
		return 1;
	}

	bigtime_t end = system_time() + duration;
	int64 changes = 0;
	while (system_time() < end) {
		gs_attribute attributes[2];
		attributes[0].attribute = B_GS_GAIN;
		attributes[0].value = (rand() % 100) / 100.0f;
		attributes[0].duration = 200000;
		attributes[0].flags = 0;
		attributes[1].attribute = B_GS_PAN;
		attributes[1].value = (rand() % 200) / 100.0f - 1.0f;
		attributes[1].duration = 200000;
		attributes[1].flags = 0;
		sound->SetAttributes(attributes, 2);
		changes++;
	}

	delete sound;
	printf("ramp: %" B_PRId64 " changes, %" B_PRId32 " hook calls\n", changes,
		calls);
	if (calls == 0) {
		printf("FAIL: the stream hook never ran; is there an audio output?\n");
		return 1;
	}
	return 0;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 100;
	bigtime_t rampTime = (argc > 2 ? atoi(argv[2]) : 10) * 1000000LL;

	BApplication app("application/x-vnd.RenkuOS-game-sound-destroy-test");
	srand(system_time());

	int failures = test_destroy(rounds);
	failures += test_ramp(rampTime);

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}

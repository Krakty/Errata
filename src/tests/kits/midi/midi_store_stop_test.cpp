// SPDX-License-Identifier: MIT
// Ticket #11269: a MIDI file did not stop playing at once when "Stop" was
// pressed in MidiPlayer.
//
// BMidiStore's run thread sprayed its events as fast as the consumer took
// them, far ahead of their time, and BMidi::Stop() sent "all notes off"
// while the thread was still delivering: Stop() had to wait for events that
// were not due yet, and a note that arrived after the "all notes off" kept
// sounding.
//
// The test plays a store of one note every 500 ms into a consumer that, like
// the software synthesizer, waits for the time of each event. It stops the
// store between two notes and checks that the notes before came at their
// times, that Stop() returns promptly, and that no note is delivered after
// Stop() was called or after the last "all notes off".
#include <MidiStore.h>
#include <OS.h>
#include <stdio.h>


static const int kMaxNotes = 64;


class Recorder : public BMidi {
public:
	Recorder()
		:
		fNoteCount(0),
		fLastAllNotesOff(0),
		fNotesAfterAllNotesOff(0)
	{
	}

	virtual void NoteOn(uchar channel, uchar note, uchar velocity,
		uint32 time)
	{
		snooze_until((bigtime_t)time * 1000, B_SYSTEM_TIMEBASE);
		if (fNoteCount < kMaxNotes)
			fNoteTimes[fNoteCount] = system_time();
		fNoteCount++;
		if (fLastAllNotesOff != 0)
			fNotesAfterAllNotesOff++;
	}

	virtual void ControlChange(uchar channel, uchar controlNumber,
		uchar controlValue, uint32 time)
	{
		snooze_until((bigtime_t)time * 1000, B_SYSTEM_TIMEBASE);
		if (controlNumber == B_ALL_NOTES_OFF) {
			fLastAllNotesOff = system_time();
			fNotesAfterAllNotesOff = 0;
		}
	}

	int32		fNoteCount;
	bigtime_t	fNoteTimes[kMaxNotes];
	bigtime_t	fLastAllNotesOff;
	int32		fNotesAfterAllNotesOff;
};


int
main()
{
	BMidiStore store;
	for (int i = 0; i < 40; i++)
		store.NoteOn(1, 60 + i % 12, 100, i * 500);

	Recorder recorder;
	store.Connect(&recorder);

	store.Start();
	snooze(1250000);
		// notes at 0, 500 and 1000 ms were due; the next is due at 1500 ms

	int32 notesBeforeStop = recorder.fNoteCount;
	bigtime_t stopTime = system_time();
	store.Stop();
	bigtime_t stopDuration = system_time() - stopTime;

	snooze(3000000);
	store.Disconnect(&recorder);

	int32 notesAfterStop = recorder.fNoteCount - notesBeforeStop;
	printf("notes delivered before Stop(): %d\n", (int)notesBeforeStop);
	printf("Stop() took %lld ms\n", (long long)(stopDuration / 1000));
	printf("notes delivered after Stop() was called: %d\n",
		(int)notesAfterStop);
	printf("notes delivered after the last \"all notes off\": %d\n",
		(int)recorder.fNotesAfterAllNotesOff);

	bool ok = true;
	if (notesBeforeStop != 3) {
		printf("expected 3 notes before Stop()\n");
		ok = false;
	} else {
		// the notes must still come at their times
		for (int i = 1; i < 3; i++) {
			bigtime_t interval
				= recorder.fNoteTimes[i] - recorder.fNoteTimes[i - 1];
			printf("note %d came %lld ms after note %d\n", i,
				(long long)(interval / 1000), i - 1);
			if (interval < 450000 || interval > 550000) {
				printf("expected 500 ms\n");
				ok = false;
			}
		}
	}
	if (recorder.fLastAllNotesOff == 0) {
		printf("no \"all notes off\" was delivered\n");
		ok = false;
	}
	if (stopDuration > 150000) {
		printf("Stop() waited for an event that was not due\n");
		ok = false;
	}
	if (notesAfterStop > 0) {
		printf("notes that were not due were delivered after Stop()\n");
		ok = false;
	}
	if (recorder.fNotesAfterAllNotesOff > 0) {
		printf("a note was delivered after the last \"all notes off\"\n");
		ok = false;
	}

	printf(ok ? "PASS\n" : "FAIL\n");
	return ok ? 0 : 1;
}

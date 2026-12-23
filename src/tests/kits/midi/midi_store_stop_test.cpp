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
// The tests play one note every 500 ms into a consumer that, like the
// software synthesizer, waits for the time of each event:
//
//	stop		Stop() between two notes: the notes before came at their
//				times, Stop() returns promptly, no note is delivered after
//				Stop() was called or after the last "all notes off".
//	restart		Start() right after Stop() plays (the store used to count
//				as running for a moment longer, and Start() did nothing).
//	inflight	Stop() at the moment a note goes out, directly and through
//				a BMidiSynthFile (which disconnects right after stopping its
//				store): no note after the last "all notes off".
//	pause		Pause() and Resume() of a BMidiSynthFile between two notes:
//				the next note comes later by the time of the pause.
//	hook		A BMidiSynthFile that is deleted, or whose file is unloaded,
//				from its own file hook (run with a guarded heap to see the
//				run thread write to the freed store).
//
// usage: midi_store_stop_test [rounds [test ...]]
#include <Entry.h>
#include <File.h>
#include <MidiStore.h>
#include <MidiSynthFile.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static const int kMaxNotes = 64;
static const char* kFilePath = "/tmp/midi_store_stop_test.mid";


struct Record {
	Record()
	{
		Reset();
	}

	void Reset()
	{
		noteCount = 0;
		lastAllNotesOff = 0;
		notesAfterAllNotesOff = 0;
	}

	void NoteOn(uint32 time)
	{
		snooze_until((bigtime_t)time * 1000, B_SYSTEM_TIMEBASE);
		if (noteCount < kMaxNotes)
			noteTimes[noteCount] = system_time();
		noteCount++;
		if (lastAllNotesOff != 0)
			notesAfterAllNotesOff++;
	}

	void ControlChange(uchar controlNumber, uint32 time)
	{
		snooze_until((bigtime_t)time * 1000, B_SYSTEM_TIMEBASE);
		if (controlNumber == B_ALL_NOTES_OFF) {
			lastAllNotesOff = system_time();
			notesAfterAllNotesOff = 0;
		}
	}

	int32		noteCount;
	bigtime_t	noteTimes[kMaxNotes];
	bigtime_t	lastAllNotesOff;
	int32		notesAfterAllNotesOff;
};


class Recorder : public BMidi, public Record {
public:
	virtual void NoteOn(uchar channel, uchar note, uchar velocity,
		uint32 time)
	{
		Record::NoteOn(time);
	}

	virtual void ControlChange(uchar channel, uchar controlNumber,
		uchar controlValue, uint32 time)
	{
		Record::ControlChange(controlNumber, time);
	}
};


// A BMidiSynthFile that records the events of its file instead of playing
// them.
class RecordingSynthFile : public BMidiSynthFile, public Record {
public:
	virtual void NoteOn(uchar channel, uchar note, uchar velocity,
		uint32 time)
	{
		Record::NoteOn(time);
	}

	virtual void NoteOff(uchar channel, uchar note, uchar velocity,
		uint32 time)
	{
	}

	virtual void ControlChange(uchar channel, uchar controlNumber,
		uchar controlValue, uint32 time)
	{
		Record::ControlChange(controlNumber, time);
	}

	virtual void ProgramChange(uchar channel, uchar programNumber,
		uint32 time)
	{
	}
};


// Stop() through the BMidi interface, as programs built before BMidiStore
// had a Stop() of its own do it (and so that this test runs with their
// libmidi, too): the compiler must not know what kind of BMidi it is.
static void
stop(BMidi* midi)
{
	BMidi* volatile object = midi;
	object->Stop();
}


static void
fill_store(BMidiStore& store, int notes, int interval)
{
	for (int i = 0; i < notes; i++)
		store.NoteOn(1, 60 + i % 12, 100, i * interval);
}


static bool
write_file(int notes, int interval, entry_ref& ref)
{
	BFile file(kFilePath, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK || get_ref_for_path(kFilePath, &ref) != B_OK)
		return false;
	file.Unset();

	BMidiStore store;
	fill_store(store, notes, interval);
	return store.Export(&ref, 0) == B_OK;
}


static bool
test_stop()
{
	BMidiStore store;
	fill_store(store, 40, 500);

	Recorder recorder;
	store.Connect(&recorder);

	store.Start();
	snooze(1250000);
		// notes at 0, 500 and 1000 ms were due; the next is due at 1500 ms

	int32 notesBeforeStop = recorder.noteCount;
	bigtime_t stopTime = system_time();
	stop(&store);
	bigtime_t stopDuration = system_time() - stopTime;
	bool running = store.IsRunning();

	snooze(1000000);
	store.Disconnect(&recorder);

	int32 notesAfterStop = recorder.noteCount - notesBeforeStop;
	printf("notes delivered before Stop(): %d\n", (int)notesBeforeStop);
	printf("Stop() took %lld ms\n", (long long)(stopDuration / 1000));
	printf("notes delivered after Stop() was called: %d\n",
		(int)notesAfterStop);
	printf("notes delivered after the last \"all notes off\": %d\n",
		(int)recorder.notesAfterAllNotesOff);

	bool ok = true;
	if (notesBeforeStop != 3) {
		printf("expected 3 notes before Stop()\n");
		ok = false;
	} else {
		// the notes must still come at their times
		for (int i = 1; i < 3; i++) {
			bigtime_t interval
				= recorder.noteTimes[i] - recorder.noteTimes[i - 1];
			printf("note %d came %lld ms after note %d\n", i,
				(long long)(interval / 1000), i - 1);
			if (interval < 450000 || interval > 550000) {
				printf("expected 500 ms\n");
				ok = false;
			}
		}
	}
	if (recorder.lastAllNotesOff == 0) {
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
	if (recorder.notesAfterAllNotesOff > 0) {
		printf("a note was delivered after the last \"all notes off\"\n");
		ok = false;
	}
	if (running) {
		printf("the store still counted as running when Stop() returned\n");
		ok = false;
	}
	return ok;
}


static bool
test_restart()
{
	BMidiStore store;
	fill_store(store, 40, 500);

	Recorder recorder;
	store.Connect(&recorder);

	store.Start();
	snooze(1250000);
	stop(&store);
	int32 notesBefore = recorder.noteCount;
	status_t status = store.Start();
		// goes on with the note that was due at 1500 ms, at once
	snooze(300000);
	int32 notesAfter = recorder.noteCount - notesBefore;
	bool running = store.IsRunning();
	stop(&store);
	snooze(100000);
	store.Disconnect(&recorder);

	printf("Start() after Stop(): %s, running: %d, notes within 300 ms: %d\n",
		strerror(status), running, (int)notesAfter);
	if (status != B_OK || !running || notesAfter != 1) {
		printf("expected the store to play again: one note at once\n");
		return false;
	}
	return true;
}


// Stops \a midi at the moment the note due 1500 ms after the start goes out
// (it is sprayed a few milliseconds before), a little earlier or later in
// each round.
static bool
stop_in_flight(BMidi* midi, Record& record, int round)
{
	record.Reset();
	midi->Start();
	snooze(1480000 + (round % 16) * 2000);
	stop(midi);
	snooze(300000);

	printf("notes: %d, after the last \"all notes off\": %d\n",
		(int)record.noteCount, (int)record.notesAfterAllNotesOff);
	if (record.lastAllNotesOff == 0) {
		printf("no \"all notes off\" was delivered\n");
		return false;
	}
	if (record.notesAfterAllNotesOff > 0) {
		printf("a note was delivered after the last \"all notes off\"\n");
		return false;
	}
	return true;
}


static bool
test_inflight(int round)
{
	bool ok = true;
	{
		BMidiStore store;
		fill_store(store, 40, 500);
		Recorder recorder;
		store.Connect(&recorder);
		printf("BMidiStore: ");
		ok = stop_in_flight(&store, recorder, round) && ok;
		store.Disconnect(&recorder);
	}

	entry_ref ref;
	if (!write_file(40, 500, ref)) {
		printf("could not write %s\n", kFilePath);
		return false;
	}
	RecordingSynthFile file;
	if (file.LoadFile(&ref) != B_OK) {
		printf("LoadFile() failed\n");
		return false;
	}
	printf("BMidiSynthFile: ");
	ok = stop_in_flight(&file, file, round) && ok;
	return ok;
}


static bool
test_pause()
{
	entry_ref ref;
	if (!write_file(40, 500, ref)) {
		printf("could not write %s\n", kFilePath);
		return false;
	}
	RecordingSynthFile file;
	if (file.LoadFile(&ref) != B_OK) {
		printf("LoadFile() failed\n");
		return false;
	}

	file.Start();
	snooze(1250000);
		// notes at 0, 500 and 1000 ms were due; the next is due at 1500 ms
	file.Pause();
	snooze(700000);
	int32 notesBeforeResume = file.noteCount;
	bigtime_t resumeTime = system_time();
	file.Resume();
	snooze(900000);
	int32 notes = file.noteCount;
	file.Stop();
	snooze(100000);

	printf("notes before Resume(): %d, 900 ms later: %d\n",
		(int)notesBeforeResume, (int)notes);
	if (notesBeforeResume != 3 || notes != 5) {
		printf("expected 3 notes before Resume() and 2 in the 900 ms "
			"after\n");
		return false;
	}

	// 250 ms were left until the fourth note when the file was paused
	bigtime_t afterResume = file.noteTimes[3] - resumeTime;
	bigtime_t interval = file.noteTimes[4] - file.noteTimes[3];
	printf("note 3 came %lld ms after Resume(), note 4 %lld ms after "
		"note 3\n", (long long)(afterResume / 1000),
		(long long)(interval / 1000));
	if (afterResume < 170000 || afterResume > 330000) {
		printf("expected note 3 about 250 ms after Resume()\n");
		return false;
	}
	if (interval < 450000 || interval > 550000) {
		printf("expected 500 ms between the notes\n");
		return false;
	}
	return true;
}


static RecordingSynthFile* sHookFile;
static bool sHookUnload;
static sem_id sHookDone;


static void
file_hook(int32 arg)
{
	if (sHookUnload)
		sHookFile->UnloadFile();
	else
		delete sHookFile;
	release_sem(sHookDone);
}


static bool
test_hook(bool unload)
{
	entry_ref ref;
	if (!write_file(3, 50, ref)) {
		printf("could not write %s\n", kFilePath);
		return false;
	}

	sHookDone = create_sem(0, "hook done");
	sHookUnload = unload;
	sHookFile = new RecordingSynthFile;
	if (sHookFile->LoadFile(&ref) != B_OK) {
		printf("LoadFile() failed\n");
		return false;
	}
	sHookFile->SetFileHook(file_hook, 0);
	sHookFile->Start();

	bool ok = acquire_sem_etc(sHookDone, 1, B_RELATIVE_TIMEOUT, 5000000)
		== B_OK;
	delete_sem(sHookDone);
	snooze(50000);
		// the run thread returns from the hook
	printf("file %s from its hook: %s\n", unload ? "unloaded" : "deleted",
		ok ? "done" : "the hook was not called");

	if (ok && unload) {
		// the new store must work, and not count as running
		sHookFile->Reset();
		if (sHookFile->LoadFile(&ref) != B_OK || sHookFile->Start() != B_OK) {
			printf("could not play again after UnloadFile()\n");
			ok = false;
		} else {
			snooze(300000);
			printf("notes after loading again: %d\n",
				(int)sHookFile->noteCount);
			if (sHookFile->noteCount != 3) {
				printf("expected 3 notes\n");
				ok = false;
			}
		}
		delete sHookFile;
	}
	return ok;
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 1;
	int failures = 0;

	static const char* const kTests[]
		= { "stop", "restart", "inflight", "pause", "hook" };
	for (size_t t = 0; t < sizeof(kTests) / sizeof(kTests[0]); t++) {
		const char* test = kTests[t];
		bool selected = argc <= 2;
		for (int i = 2; i < argc; i++)
			selected |= strcmp(argv[i], test) == 0;
		if (!selected)
			continue;

		int failed = 0;
		for (int round = 0; round < rounds; round++) {
			printf("-- %s, round %d\n", test, round + 1);
			bool ok;
			if (strcmp(test, "stop") == 0)
				ok = test_stop();
			else if (strcmp(test, "restart") == 0)
				ok = test_restart();
			else if (strcmp(test, "inflight") == 0)
				ok = test_inflight(round);
			else if (strcmp(test, "pause") == 0)
				ok = test_pause();
			else
				ok = test_hook(false) && test_hook(true);
			if (!ok)
				failed++;
			fflush(stdout);
		}
		printf("%s: %d of %d rounds failed\n", test, failed, rounds);
		failures += failed;
	}

	remove(kFilePath);
	printf(failures == 0 ? "PASS\n" : "FAIL\n");
	return failures == 0 ? 0 : 1;
}

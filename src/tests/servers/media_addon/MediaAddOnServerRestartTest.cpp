/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test for a media_addon_server that ends on its own.

	Only the media_server starts the media_addon_server, and it did so only
	when it started itself: a media_addon_server that crashed or was killed
	stayed away until the media_server was restarted, and with it the mixer
	and every audio and video input and output.

	Lists the live nodes and the default nodes, plays sound through a
	BSoundPlayer, kills the media_addon_server, and checks that
	- a new media_addon_server runs within 60 seconds, while the
	  media_server is still the same team,
	- this application is told that the media services are up again
	  (B_MEDIA_SERVER_STARTED),
	- the mixer and the system time source are there again, the mixer in the
	  new media_addon_server, and every node that was live before is live
	  again,
	- a new BSoundPlayer plays again, if one did before.

	Usage: MediaAddOnServerRestartTest [<kills>]
	Kills the media_addon_server: sound and video of running applications
	are interrupted.
*/


#include <Application.h>
#include <MediaDefs.h>
#include <MediaRoster.h>
#include <Roster.h>
#include <SoundPlayer.h>
#include <String.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <set>
#include <string>

#include <MediaMisc.h>


typedef std::set<std::string> NameSet;

static int sKills = 1;
static int sResult = 1;
static int32 sBuffers = 0;
static int32 sStarted = 0;


static void
play_buffer(void*, void* buffer, size_t size, const media_raw_audio_format&)
{
	memset(buffer, 0, size);
	atomic_add(&sBuffers, 1);
}


//!	Whether a new BSoundPlayer gets to fill buffers within 5 seconds
static bool
sound_plays()
{
	atomic_set(&sBuffers, 0);
	BSoundPlayer player("restart test", play_buffer);
	if (player.InitCheck() != B_OK) {
		printf("  BSoundPlayer: %s\n", strerror(player.InitCheck()));
		return false;
	}
	player.Start();
	player.SetHasData(true);
	bigtime_t start = system_time();
	while (atomic_get(&sBuffers) < 3 && system_time() - start < 5000000)
		snooze(50000);
	player.Stop();
	return atomic_get(&sBuffers) >= 3;
}


static status_t
snapshot(const char* label, NameSet& names, media_node& mixer,
	media_node& timeSource)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	names.clear();

	live_node_info nodes[128];
	int32 count = 128;
	status_t status = roster->GetLiveNodes(nodes, &count);
	if (status != B_OK) {
		printf("%s: GetLiveNodes(): %s\n", label, strerror(status));
		return status;
	}

	printf("%s: %d live nodes:", label, (int)count);
	for (int32 i = 0; i < count && i < 128; i++) {
		names.insert(nodes[i].name);
		printf(" \"%s\"(%d)", nodes[i].name, (int)nodes[i].node.node);
	}
	printf("\n");

	status = roster->GetAudioMixer(&mixer);
	if (status != B_OK) {
		printf("%s: GetAudioMixer(): %s\n", label, strerror(status));
		return status;
	}
	status = roster->GetTimeSource(&timeSource);
	if (status != B_OK) {
		printf("%s: GetTimeSource(): %s\n", label, strerror(status));
		return status;
	}

	port_info mixerPort;
	status = get_port_info(mixer.port, &mixerPort);
	if (status != B_OK) {
		printf("%s: the mixer's port %d: %s\n", label, (int)mixer.port,
			strerror(status));
		return status;
	}
	printf("%s: mixer node %d in team %d, time source node %d\n", label,
		(int)mixer.node, (int)mixerPort.team, (int)timeSource.node);
	return B_OK;
}


static bool
kill_and_check(int kill, bool soundBefore)
{
	NameSet before;
	media_node mixer;
	media_node timeSource;
	if (snapshot("before", before, mixer, timeSource) != B_OK
		|| before.empty()) {
		printf("FAIL: the media services are not up before kill %d\n", kill);
		return false;
	}

	team_id mediaServer = be_roster->TeamFor(B_MEDIA_SERVER_SIGNATURE);
	team_id addOnServer = be_roster->TeamFor(B_MEDIA_ADDON_SERVER_SIGNATURE);
	if (mediaServer < 0 || addOnServer < 0) {
		printf("FAIL: media_server (%d) or media_addon_server (%d) is not "
			"running\n", (int)mediaServer, (int)addOnServer);
		return false;
	}

	int32 startedBefore = atomic_get(&sStarted);
	::kill(addOnServer, SIGKILL);
	printf("killed the media_addon_server (team %d)\n", (int)addOnServer);

	bigtime_t start = system_time();
	team_id restarted = -1;
	while (system_time() - start < 60000000) {
		restarted = be_roster->TeamFor(B_MEDIA_ADDON_SERVER_SIGNATURE);
		if (restarted >= 0 && restarted != addOnServer)
			break;
		snooze(100000);
	}
	if (restarted < 0 || restarted == addOnServer) {
		printf("FAIL: no new media_addon_server within 60 s\n");
		return false;
	}
	printf("ok: a new media_addon_server (team %d) runs after %.1f s\n",
		(int)restarted, (system_time() - start) / 1000000.0);

	int failures = 0;

	while (atomic_get(&sStarted) == startedBefore
		&& system_time() - start < 60000000) {
		snooze(100000);
	}
	if (atomic_get(&sStarted) == startedBefore) {
		printf("FAIL: the application was not told that the media services "
			"are up again\n");
		failures++;
	} else {
		printf("ok: B_MEDIA_SERVER_STARTED after %.1f s\n",
			(system_time() - start) / 1000000.0);
	}

	// the nodes, as soon as they are all back
	NameSet after;
	media_node newMixer;
	media_node newTimeSource;
	bool complete = false;
	status_t status = B_ERROR;
	while (!complete && system_time() - start < 90000000) {
		snooze(1000000);
		status = snapshot("after", after, newMixer, newTimeSource);
		complete = status == B_OK;
		for (NameSet::iterator it = before.begin();
				complete && it != before.end(); it++) {
			complete = after.find(*it) != after.end();
		}
	}
	if (!complete) {
		printf("FAIL: the nodes are not all back (%s)\n", strerror(status));
		failures++;
	} else {
		port_info port;
		if (get_port_info(newMixer.port, &port) != B_OK
			|| port.team != restarted) {
			printf("FAIL: the mixer is not in the new media_addon_server\n");
			failures++;
		} else
			printf("ok: all %d nodes are back\n", (int)before.size());
	}

	if (be_roster->TeamFor(B_MEDIA_SERVER_SIGNATURE) != mediaServer) {
		printf("FAIL: the media_server was restarted as well\n");
		failures++;
	}

	if (soundBefore) {
		if (sound_plays())
			printf("ok: sound plays again\n");
		else {
			printf("FAIL: no sound is played after the restart\n");
			failures++;
		}
	}

	return failures == 0;
}


static status_t
run_test(void*)
{
	status_t status;
	BMediaRoster* roster = BMediaRoster::Roster(&status);
	if (roster == NULL || status != B_OK) {
		printf("FAIL: no media roster: %s\n", strerror(status));
		return 1;
	}
	roster->StartWatching(be_app_messenger, B_MEDIA_SERVER_STARTED);

	bool soundBefore = sound_plays();
	printf("%s\n", soundBefore ? "sound plays"
		: "note: no sound is played on this system, not checking it");

	for (int kill = 1; kill <= sKills; kill++) {
		if (!kill_and_check(kill, soundBefore))
			return 1;
	}

	sResult = 0;
	return 0;
}


class TestApplication : public BApplication {
public:
	TestApplication()
		:
		BApplication("application/x-vnd.RenkuOS-media-addon-restart-test")
	{
	}

	virtual void ReadyToRun()
	{
		thread_id thread = spawn_thread(&_Run, "test", B_NORMAL_PRIORITY,
			NULL);
		resume_thread(thread);
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == B_MEDIA_SERVER_STARTED) {
			atomic_add(&sStarted, 1);
			return;
		}
		BApplication::MessageReceived(message);
	}

private:
	static status_t _Run(void*)
	{
		run_test(NULL);
		printf("%s\n", sResult == 0 ? "PASS" : "FAIL");
		_exit(sResult);
		return B_OK;
	}
};


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1)
		sKills = atoi(argv[1]);

	TestApplication app;
	app.Run();
	return sResult;
}

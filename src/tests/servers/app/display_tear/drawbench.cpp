// SPDX-License-Identifier: MIT
// drawbench: how fast app_server draws to the screen. Each test runs for a
// fixed time and prints operations per second.
//   drawbench [seconds per test]
#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>
#include <Window.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

// Load-insensitive metrics: CPU time per test of this client, of app_server
// and of the driver's update thread, and the counters of a stats build of
// the driver (none otherwise).
static team_id sServer = -1;
static thread_id sUpdate = -1;
static int sDevice = -1;
static const uint32 kGetStats = 0x7fff5354;
static const int kStats = 16;

struct Sample {
	bigtime_t client, server, update;
	int64 stats[kStats];
	bool haveStats;
};

static bigtime_t
team_cpu(team_id team)
{
	team_usage_info usage;
	if (get_team_usage_info(team, B_TEAM_USAGE_SELF, &usage) != B_OK)
		return 0;
	return usage.user_time + usage.kernel_time;
}

static void
find_sources()
{
	int32 cookie = 0;
	team_info team;
	while (get_next_team_info(&cookie, &team) == B_OK) {
		if (strstr(team.args, "app_server") != NULL)
			sServer = team.team;
	}
	cookie = 0;
	thread_info thread;
	while (get_next_thread_info(B_SYSTEM_TEAM, &cookie, &thread) == B_OK) {
		if (strcmp(thread.name, "virtio_gpu update") == 0)
			sUpdate = thread.thread;
	}
	sDevice = open("/dev/graphics/virtio/0", O_RDONLY);
}

static Sample
sample()
{
	Sample s = {};
	s.client = team_cpu(B_CURRENT_TEAM);
	s.server = sServer >= 0 ? team_cpu(sServer) : 0;
	thread_info thread;
	if (sUpdate >= 0 && get_thread_info(sUpdate, &thread) == B_OK)
		s.update = thread.user_time + thread.kernel_time;
	s.haveStats = sDevice >= 0
		&& ioctl(sDevice, kGetStats, s.stats, sizeof(s.stats)) == 0;
	return s;
}

static Sample sStart;

static double sSeconds = 3.0;
static const char* sOnly = NULL;
	// drawbench [seconds per test [test]]: with a test, only that one runs

class BenchWindow : public BWindow {
public:
	BenchWindow()
		: BWindow(BRect(100, 80, 899, 679), "drawbench", B_TITLED_WINDOW,
			B_NOT_RESIZABLE | B_NOT_ZOOMABLE | B_ASYNCHRONOUS_CONTROLS)
	{
		fView = new BView(Bounds(), "v", B_FOLLOW_ALL, 0);
		fView->SetViewColor(B_TRANSPARENT_COLOR);
		AddChild(fView);
	}

	BView* fView;
};

static void
report(const char* name, int64 ops, bigtime_t elapsed)
{
	Sample end = sample();
	printf("%-16s %10.0f ops/s  (%lld ops in %.2f s)\n", name,
		ops / (elapsed / 1e6), (long long)ops, elapsed / 1e6);
	printf("cpu %s ops %lld client_us %lld server_us %lld update_us %lld",
		name, (long long)ops, (long long)(end.client - sStart.client),
		(long long)(end.server - sStart.server),
		(long long)(end.update - sStart.update));
	if (end.haveStats && sStart.haveStats) {
		printf(" stats");
		for (int i = 0; i < kStats; i++)
			printf(" %lld", (long long)(end.stats[i] - sStart.stats[i]));
	}
	printf("\n");
	fflush(stdout);
}

int
main(int argc, char** argv)
{
	if (argc > 1)
		sSeconds = atof(argv[1]);
	if (argc > 2)
		sOnly = argv[2];
	BApplication app("application/x-vnd.renku-drawbench");
	BenchWindow* window = new BenchWindow();
	window->Show();
	snooze(1000000);
	BView* view = window->fView;
	find_sources();
	srand(1);

	// small fills, each flushed: the typical update of a control
	if (sOnly == NULL || strcmp(sOnly, "fill40-flush") == 0) {
		sStart = sample();
		bigtime_t start = system_time();
		int64 ops = 0;
		while (system_time() - start < sSeconds * 1e6) {
			window->Lock();
			for (int i = 0; i < 50; i++) {
				float x = rand() % 760, y = rand() % 560;
				view->SetHighColor(rand() & 255, rand() & 255, rand() & 255);
				view->FillRect(BRect(x, y, x + 39, y + 39));
				view->Flush();
				ops++;
			}
			window->Unlock();
		}
		window->Lock(); view->Sync(); window->Unlock();
		report("fill40-flush", ops, system_time() - start);
	}

	// large fills, synced: full redraws of a window
	if (sOnly == NULL || strcmp(sOnly, "fill-window-sync") == 0) {
		sStart = sample();
		bigtime_t start = system_time();
		int64 ops = 0;
		while (system_time() - start < sSeconds * 1e6) {
			window->Lock();
			view->SetHighColor(rand() & 255, rand() & 255, rand() & 255);
			view->FillRect(view->Bounds());
			view->Sync();
			window->Unlock();
			ops++;
		}
		report("fill-window-sync", ops, system_time() - start);
	}

	// text
	if (sOnly == NULL || strcmp(sOnly, "text-20-flush") == 0) {
		sStart = sample();
		bigtime_t start = system_time();
		int64 ops = 0;
		window->Lock();
		view->SetLowColor(255, 255, 255);
		window->Unlock();
		while (system_time() - start < sSeconds * 1e6) {
			window->Lock();
			for (int i = 0; i < 20; i++) {
				float x = rand() % 600, y = 20 + rand() % 560;
				view->SetHighColor(rand() & 127, rand() & 127, rand() & 127);
				view->DrawString("The quick brown fox jumps", BPoint(x, y));
				ops++;
			}
			view->Flush();
			window->Unlock();
		}
		window->Lock(); view->Sync(); window->Unlock();
		report("text-20-flush", ops, system_time() - start);
	}

	// blits within the window, as scrolling does
	if (sOnly == NULL || strcmp(sOnly, "copybits-sync") == 0) {
		sStart = sample();
		bigtime_t start = system_time();
		int64 ops = 0;
		while (system_time() - start < sSeconds * 1e6) {
			window->Lock();
			view->CopyBits(BRect(0, 10, 799, 599), BRect(0, 0, 799, 589));
			view->Sync();
			window->Unlock();
			ops++;
		}
		report("copybits-sync", ops, system_time() - start);
	}

	// bitmaps, as a video or a GL/Vulkan view presents its frames
	if (sOnly == NULL || strcmp(sOnly, "bitmap640-sync") == 0) {
		BBitmap bitmap(BRect(0, 0, 639, 479), B_RGB32);
		uint32* bits = (uint32*)bitmap.Bits();
		sStart = sample();
		bigtime_t start = system_time();
		int64 ops = 0;
		while (system_time() - start < sSeconds * 1e6) {
			uint32 color = (rand() & 0xffffff) | 0xff000000;
			for (int i = 0; i < 640 * 480; i += 64)
				bits[i] = color;
			window->Lock();
			view->DrawBitmap(&bitmap, BPoint(80, 60));
			view->Sync();
			window->Unlock();
			ops++;
		}
		report("bitmap640-sync", ops, system_time() - start);
	}

	window->Lock();
	window->Quit();
	return 0;
}
